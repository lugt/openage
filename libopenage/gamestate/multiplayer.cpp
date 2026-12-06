// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QCoreApplication>
#include <QDataStream>
#include <QHostAddress>
#include <QIODevice>
#include <QTcpServer>
#include <QTcpSocket>

#include "config.h"
#include "coord/phys.h"
#include "cvar/cvar.h"
#include "error/error.h"
#include "event/event_loop.h"
#include "gamestate/component/internal/activity.h"
#include "gamestate/component/internal/commands/types.h"
#include "gamestate/component/internal/ownership.h"
#include "gamestate/component/internal/position.h"
#include "gamestate/entity_factory.h"
#include "gamestate/game.h"
#include "gamestate/game_entity.h"
#include "gamestate/game_state.h"
#include "gamestate/manager.h"
#include "gamestate/map.h"
#include "gamestate/player.h"
#include "gamestate/simulation.h"
#include "gamestate/terrain_factory.h"
#include "gamestate/visibility.h"
#include "log/log.h"
#include "testing/testing.h"
#include "time/time.h"
#include "time/time_loop.h"
#include "util/fslike/directory.h"

export module openage.gamestate.multiplayer;

export namespace openage::gamestate::multiplayer {

/** Move intent delivered in order by a seat's in-process connection. */
struct MoveOrder {
	uint64_t sequence;
	entity_id_t entity;
	coord::phys3 destination;
};

/** Admission to the event loop, evaluated at the authoritative batch time. */
struct MoveResult {
	uint64_t sequence;
	bool accepted;
};

/** Replacement trajectory starting at the enclosing snapshot's timestamp. */
struct EntityView {
	entity_id_t id;
	player_id_t owner;
	std::vector<curve::Keyframe<coord::phys3>> position;
	std::vector<curve::Keyframe<coord::phys_angle_t>> facing;
};

/** Complete visibility-filtered state for one seat at a settled batch boundary. */
struct SeatView {
	time::time_t at;
	uint64_t revision;
	size_t width;
	size_t height;
	std::vector<TileVisibility> tiles;
	std::vector<EntityView> entities;
	std::vector<MoveResult> move_results;
};

/**
 * Drive an initialized simulation and publish views for fixed player seats.
 * All methods run on the same thread, which exclusively drives the simulation.
 */
class Match {
public:
	/** Bind two distinct player seats before the first batch. */
	Match(GameSimulation &simulation, player_id_t first, player_id_t second);

	/** Queue a new intent for a seat. Sequences start at one and are strictly increasing. */
	bool submit_move(player_id_t seat, MoveOrder order);

	/** Apply the pending commands and settle the event loop at a later time. */
	void advance(time::time_t at);

	/** Read the latest immutable view, if the seat has received its first batch. */
	std::shared_ptr<const SeatView> view(player_id_t seat) const;

private:
	struct Seat {
		uint64_t sequence{};
		std::shared_ptr<const SeatView> view;
	};

	GameSimulation &simulation;
	std::map<player_id_t, Seat> seats;
	std::vector<std::pair<player_id_t, MoveOrder>> pending;
	std::optional<time::time_t> last_batch;
	uint64_t revision{};
};

} // namespace openage::gamestate::multiplayer

namespace openage::gamestate::multiplayer {

namespace {

template <typename T, typename Curve>
std::vector<curve::Keyframe<T>> trajectory(const Curve &source, time::time_t at, time::time_t through) {
	std::vector<curve::Keyframe<T>> result{{at, source.get(at)}};
	if (through == at) {
		return result;
	}

	const auto &frames = source.get_container();
	for (auto it = frames.begin() + frames.last(at) + 1; it != frames.end() and it->time() <= through; ++it) {
		result.push_back(*it);
	}
	if (result.back().time() < through) {
		result.emplace_back(through, source.get(through));
	}
	return result;
}

bool permits_move(const GameState &state, player_id_t seat, const MoveOrder &order, time::time_t at) {
	const auto &bounds = state.get_map()->get_size();
	const auto &to = order.destination;
	if (state.get_player(seat)->is_eliminated() or not state.has_game_entity(order.entity)
	    or to.ne < 0 or to.se < 0
	    or to.ne >= coord::phys_t::from_int(bounds[0]) or to.se >= coord::phys_t::from_int(bounds[1])) {
		return false;
	}
	const auto unit = state.get_game_entity(order.entity);
	const auto owner = unit->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP);
	return owner and owner->get_owners().get(at) == seat and not unit->is_dead() and not unit->is_embarked()
	    and unit->has_component(component::component_t::MOVE);
}

} // namespace

Match::Match(GameSimulation &simulation, player_id_t first, player_id_t second) :
	simulation{simulation} {
	ENSURE(simulation.get_lifecycle() == SimulationLifecycle::Initialized
	           and not simulation.is_playing_replay() and not simulation.records_replay(),
	       "Multiplayer requires an initialized live simulation");
	const auto state = simulation.get_game()->get_state();
	ENSURE(state->get_map() and first != second and state->get_players().contains(first)
	           and state->get_players().contains(second),
	       "Multiplayer requires a map and two distinct player seats");
	state->set_no_fog_cheat(false);
	state->set_reveal_map_cheat(false);
	state->enable_fog();
	this->seats.try_emplace(first);
	this->seats.try_emplace(second);
}

bool Match::submit_move(player_id_t seat, MoveOrder order) {
	const auto found = this->seats.find(seat);
	if (found == this->seats.end() or order.sequence <= found->second.sequence) {
		return false;
	}
	this->pending.emplace_back(seat, order);
	found->second.sequence = order.sequence;
	return true;
}

void Match::advance(time::time_t at) {
	const auto loop = this->simulation.get_event_loop();
	const auto lock = loop->lock_for_checkpoint();
	ENSURE(this->simulation.get_lifecycle() == SimulationLifecycle::Initialized
	           and at >= loop->checkpoint_time() and (not this->last_batch or at > *this->last_batch),
	       "Multiplayer batches must advance an initialized simulation in time order");
	const auto state = this->simulation.get_game()->get_state();
	ENSURE(state->is_fog_enabled() and not state->is_no_fog_cheat() and not state->is_reveal_map_cheat(),
	       "Multiplayer views require fog");

	// Settle intervening events before validating commands scheduled for this boundary.
	if (at > loop->checkpoint_time()) {
		loop->reach_time(at, state);
	}
	std::map<player_id_t, std::vector<MoveResult>> results;
	for (const auto &[seat, order] : this->pending) {
		bool accepted = false;
		if (permits_move(*state, seat, order, at)) {
			accepted = bool(this->simulation.submit_player_event("game.send_command", at, {
				{"type", component::command::command_t::MOVE},
				{"entity_ids", std::vector{order.entity}},
				{"target", coord::phys3{order.destination.ne, order.destination.se, 0}},
				{"issuer", seat},
			}));
		}
		results[seat].push_back({order.sequence, accepted});
	}
	this->pending.clear();
	loop->reach_time(at, state);
	state->update_visibility(at);
	state->update_player_economies(at);

	++this->revision;
	for (auto &[seat, connection] : this->seats) {
		const auto visible = state->visibility(seat);
		ENSURE(visible, "Multiplayer seat has no visibility snapshot");
		SeatView view{at, this->revision, visible->width, visible->height, visible->tiles, {}, std::move(results[seat])};
		view.entities.reserve(visible->entities.size());
		for (const auto &entry : visible->entities) {
			const auto entity = state->get_game_entity(entry.id);
			const auto position = entity->try_get_component_as<component::Position>(component::component_t::POSITION);
			// A visible enemy's planned route may pass into unexplored terrain.
			const auto through = entry.owner == seat ? at + time::time_t::from_double(0.25) : at;
			view.entities.push_back({
				entry.id,
				entry.owner,
				trajectory<coord::phys3>(position->get_positions(), at, through),
				trajectory<coord::phys_angle_t>(position->get_angles(), at, through),
			});
		}
		connection.view = std::make_shared<const SeatView>(std::move(view));
	}
	this->last_batch = at;
}

std::shared_ptr<const SeatView> Match::view(player_id_t seat) const {
	const auto found = this->seats.find(seat);
	return found == this->seats.end() ? nullptr : found->second.view;
}

namespace {

constexpr quint16 protocol_version = 1;
constexpr quint32 join_size = 3;
constexpr quint32 move_size = 32;

QByteArray frame_packet(const QByteArray &payload) {
	QByteArray packet;
	QDataStream header{&packet, QIODevice::WriteOnly};
	header << quint32(payload.size());
	packet.append(payload);
	return packet;
}

QByteArray encode_view(const SeatView &view) {
	QByteArray payload;
	QDataStream stream{&payload, QIODevice::WriteOnly};
	stream << protocol_version << quint64(view.revision) << qint64(view.at.get_raw_value())
	       << quint32(view.width) << quint32(view.height);
	for (auto tile : view.tiles) {
		stream << quint8(tile);
	}
	stream << quint32(view.entities.size());
	for (const auto &entity : view.entities) {
		stream << quint64(entity.id) << quint64(entity.owner) << quint32(entity.position.size());
		for (const auto &frame : entity.position) {
			const auto &pos = frame.val();
			stream << qint64(frame.time().get_raw_value()) << qint64(pos.ne.get_raw_value())
			       << qint64(pos.se.get_raw_value()) << qint64(pos.up.get_raw_value());
		}
		stream << quint32(entity.facing.size());
		for (const auto &frame : entity.facing) {
			stream << qint64(frame.time().get_raw_value()) << qint32(frame.val().get_raw_value());
		}
	}
	stream << quint32(view.move_results.size());
	for (const auto &result : view.move_results) {
		stream << quint64(result.sequence) << quint8(result.accepted);
	}

	return frame_packet(payload);
}

class Connection {
public:
	explicit Connection(QTcpSocket *socket) :
		socket{socket} {
		this->socket->setReadBufferSize(4096);
	}

	std::optional<QByteArray> read_frame(quint32 expected_size) {
		this->input.append(this->socket->readAll());
		if (this->input.size() < 4) {
			return std::nullopt;
		}
		QDataStream header{this->input};
		quint32 size{};
		header >> size;
		if (size != expected_size or this->input.size() > 4096) {
			this->socket->abort();
			return std::nullopt;
		}
		if (this->input.size() < 4 + size) {
			return std::nullopt;
		}
		auto payload = this->input.mid(4, size);
		this->input.remove(0, 4 + size);
		return payload;
	}

	std::unique_ptr<QTcpSocket> socket;
	std::optional<player_id_t> seat;

private:
	QByteArray input;
};

} // namespace

/** Encode the first client frame for a loopback seat. */
export QByteArray encode_join(uint8_t seat) {
	QByteArray payload;
	QDataStream stream{&payload, QIODevice::WriteOnly};
	stream << protocol_version << quint8(seat);
	return frame_packet(payload);
}

/** Encode a move using the raw fixed-point coordinate representation. */
export QByteArray encode_move(const MoveOrder &order) {
	QByteArray payload;
	QDataStream stream{&payload, QIODevice::WriteOnly};
	stream << quint64(order.sequence) << quint64(order.entity)
	       << qint64(order.destination.ne.get_raw_value()) << qint64(order.destination.se.get_raw_value());
	return frame_packet(payload);
}

/** Decode one complete snapshot payload. Return an empty value for malformed data. */
export std::optional<SeatView> decode_view(const QByteArray &payload) {
	QDataStream stream{payload};
	auto fits = [&](quint64 count, quint64 size) {
		return stream.status() == QDataStream::Ok and count * size <= quint64(stream.device()->bytesAvailable());
	};
	quint16 version{};
	quint64 revision{};
	qint64 at{};
	quint32 width{}, height{};
	stream >> version >> revision >> at >> width >> height;
	if (version != protocol_version or revision == 0 or at < 0 or width == 0 or height == 0
	    or not fits(width, height)) {
		return std::nullopt;
	}
	SeatView view{time::time_t::from_raw_value(at), revision, width, height, {}, {}, {}};
	const auto tiles = quint64(width) * height;
	view.tiles.reserve(tiles);
	for (quint64 i = 0; i < tiles; ++i) {
		quint8 tile{};
		stream >> tile;
		if (tile > quint8(TileVisibility::Visible)) {
			return std::nullopt;
		}
		view.tiles.push_back(static_cast<TileVisibility>(tile));
	}
	quint32 entities{};
	stream >> entities;
	if (not fits(entities, 24)) {
		return std::nullopt;
	}
	for (quint32 i = 0; i < entities; ++i) {
		quint64 id{}, owner{};
		quint32 count{};
		stream >> id >> owner >> count;
		if (count == 0 or not fits(count, 32)) {
			return std::nullopt;
		}
		EntityView &entity = view.entities.emplace_back(EntityView{id, owner, {}, {}});
		for (quint32 j = 0; j < count; ++j) {
			qint64 timestamp{}, ne{}, se{}, up{};
			stream >> timestamp >> ne >> se >> up;
			if (j == 0 ? timestamp != at : timestamp < entity.position.back().time().get_raw_value()) {
				return std::nullopt;
			}
			entity.position.emplace_back(time::time_t::from_raw_value(timestamp), coord::phys3{
				coord::phys_t::from_raw_value(ne), coord::phys_t::from_raw_value(se), coord::phys_t::from_raw_value(up)});
		}
		stream >> count;
		if (count == 0 or not fits(count, 12)) {
			return std::nullopt;
		}
		for (quint32 j = 0; j < count; ++j) {
			qint64 timestamp{};
			qint32 angle{};
			stream >> timestamp >> angle;
			if (j == 0 ? timestamp != at : timestamp < entity.facing.back().time().get_raw_value()) {
				return std::nullopt;
			}
			entity.facing.emplace_back(time::time_t::from_raw_value(timestamp), coord::phys_angle_t::from_raw_value(angle));
		}
	}
	quint32 results{};
	stream >> results;
	if (not fits(results, 9)) {
		return std::nullopt;
	}
	for (quint32 i = 0; i < results; ++i) {
		quint64 sequence{};
		quint8 accepted{};
		stream >> sequence >> accepted;
		if (accepted > 1) {
			return std::nullopt;
		}
		view.move_results.push_back({sequence, bool(accepted)});
	}
	if (not stream.atEnd()) {
		return std::nullopt;
	}
	return view;
}

/** Run a local, two-seat TCP session on the current simulation thread. */
export void serve_loopback(Match &match, const std::array<player_id_t, 2> &seats) {
	using namespace std::chrono;
	QTcpServer listener;
	ENSURE(listener.listen(QHostAddress::LocalHost), "Could not listen on localhost");
	log::log(INFO << "Multiplayer listening on 127.0.0.1:" << listener.serverPort());
	std::vector<Connection> peers;
	const auto deadline = steady_clock::now() + seconds{30};
	auto at = time::TIME_ZERO;
	while (steady_clock::now() < deadline) {
		listener.waitForNewConnection(5);
		while (auto *socket = listener.nextPendingConnection()) {
			if (peers.size() >= seats.size()) {
				delete socket;
			}
			else {
				peers.emplace_back(socket);
			}
		}
		for (auto &peer : peers) {
			peer.socket->waitForReadyRead(0);
			if (not peer.seat) {
				if (const auto frame = peer.read_frame(join_size)) {
					QDataStream input{*frame};
					quint16 version{};
					quint8 slot{};
					input >> version >> slot;
					if (version != protocol_version or slot >= seats.size()
					    or std::ranges::any_of(peers, [&](const auto &other) { return other.seat == seats[slot]; })) {
						peer.socket->abort();
						continue;
					}
					peer.seat = seats[slot];
				}
			}
			if (peer.seat) {
				while (const auto frame = peer.read_frame(move_size)) {
					QDataStream input{*frame};
					quint64 sequence{}, entity{};
					qint64 ne{}, se{};
					input >> sequence >> entity >> ne >> se;
					match.submit_move(*peer.seat, {sequence, entity, {
						coord::phys_t::from_raw_value(ne), coord::phys_t::from_raw_value(se), 0}});
				}
			}
		}
		std::erase_if(peers, [](const auto &peer) { return peer.socket->state() == QAbstractSocket::UnconnectedState; });
		match.advance(at);
		for (const auto &peer : peers) {
			if (peer.seat) {
				if (peer.socket->bytesToWrite() > 1024 * 1024) {
					peer.socket->abort();
					continue;
				}
				peer.socket->write(encode_view(*match.view(*peer.seat)));
				peer.socket->flush();
			}
		}
		at += time::time_t::from_double(0.05);
		std::this_thread::sleep_for(milliseconds{50});
	}
}

} // namespace openage::gamestate::multiplayer

namespace openage::gamestate::tests {

export extern "C++" void multiplayer_snapshot_codec() {
	using namespace multiplayer;
	const SeatView view{time::time_t{1}, 3, 2, 1, {TileVisibility::Visible, TileVisibility::Unexplored},
	                    {{9, 1, {{time::time_t{1}, {3, 5, 0}}},
	                      {{time::time_t{1}, coord::phys_angle_t{45}}, {time::time_t{2}, coord::phys_angle_t{45}},
	                       {time::time_t{2}, coord::phys_angle_t{90}}}}}, {{2, true}}};
	const auto payload = encode_view(view).mid(4);
	const auto decoded = decode_view(payload);
	TESTEQUALS(decoded.has_value(), true);
	TESTEQUALS(decoded->revision, 3u);
	TESTEQUALS(decoded->tiles.size(), 2u);
	TESTEQUALS(decoded->entities.at(0).position.at(0).val().ne.to_double(), 3.0);
	TESTEQUALS(decoded->entities.at(0).facing.at(2).val().to_double(), 90.0);
	TESTEQUALS(decoded->move_results.at(0).accepted, true);
	TESTEQUALS(decode_view(payload.chopped(1)).has_value(), false);
	TESTEQUALS(decode_view(payload + '\0').has_value(), false);
}

namespace {

auto configure_multiplayer(GameSimulation &simulation) {
	simulation.set_modpacks({"de2_base"});
	simulation.initialize();
	const auto state = simulation.get_game()->get_state();
	const auto loop = simulation.get_event_loop();
	const auto factory = simulation.get_entity_factory();
	state->add_player(factory->add_player(loop, state, "", 1));
	TerrainFactory terrain_factory;
	std::vector<std::shared_ptr<TerrainChunk>> chunks;
	for (int se : {0, 8}) {
		for (int ne : {0, 8}) {
			chunks.push_back(terrain_factory.add_chunk_with_tiles(
				state, {8, 8}, {ne, se}, {"de2_base.data.terrain.grass.grass.Grass"}));
		}
	}
	state->set_map(std::make_shared<Map>(state, terrain_factory.add_terrain({16, 16}, std::move(chunks))));

	auto spawn = [&](player_id_t seat, coord::phys3 initial) {
		auto unit = factory->add_game_entity(
			loop, state, seat, "de2_base.data.game_entity.generic.villager.villager.Villager", false);
		unit->try_get_component_as<component::Position>(component::component_t::POSITION)->set_position(0, initial);
		unit->try_get_component_as<component::Ownership>(component::component_t::OWNERSHIP)->set_owner(0, seat);
		unit->line_of_sight = 4;
		state->add_game_entity(unit);
		unit->try_get_component_as<component::Activity>(component::component_t::ACTIVITY)->init(time::TIME_ZERO);
		unit->get_manager()->run_activity_system(time::TIME_ZERO);
		return unit->get_id();
	};

	const auto first = spawn(0, {3, 5, 0});
	const auto second = spawn(1, {12, 5, 0});
	return std::pair{first, second};
}

} // namespace

export extern "C++" void multiplayer_loopback() {
	char name[] = "openage-multiplayer";
	char *argv[]{name, nullptr};
	int argc = 1;
	std::optional<QCoreApplication> app;
	if (not QCoreApplication::instance()) {
		app.emplace(argc, argv);
	}
	const auto root = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir)->root();
	GameSimulation simulation{root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>()};
	configure_multiplayer(simulation);
	multiplayer::Match match{simulation, 0, 1};
	multiplayer::serve_loopback(match, {0, 1});
}

export extern "C++" void multiplayer_seat_views() {
	const auto root = std::make_shared<util::fslike::Directory>(config::buildsystem_sourcefile_dir)->root();
	GameSimulation simulation{root, std::make_shared<cvar::CVarManager>(root), std::make_shared<time::TimeLoop>()};
	const auto [first, second] = configure_multiplayer(simulation);
	multiplayer::Match match{simulation, 0, 1};
	match.advance(time::TIME_ZERO);
	const auto initial = match.view(0);
	const auto contains = [](const multiplayer::SeatView &view, entity_id_t id) {
		return std::ranges::find(view.entities, id, &multiplayer::EntityView::id) != view.entities.end();
	};
	TESTEQUALS(contains(*initial, first), true);
	TESTEQUALS(contains(*initial, second), false);
	TESTEQUALS(contains(*match.view(1), first), false);
	TESTEQUALS(contains(*match.view(1), second), true);
	TESTEQUALS(match.submit_move(0, {1, first, {10, 5, 0}}), true);
	TESTEQUALS(match.submit_move(0, {1, first, {2, 5, 0}}), false);
	TESTEQUALS(match.submit_move(1, {1, first, {2, 5, 0}}), true);

	match.advance(time::time_t{1});
	const auto moving = match.view(0);
	TESTEQUALS(moving->move_results.size(), 1u);
	TESTEQUALS(moving->move_results.front().accepted, true);
	TESTEQUALS(match.view(1)->move_results.size(), 1u);
	TESTEQUALS(match.view(1)->move_results.front().accepted, false);
	const auto motion = std::ranges::find(moving->entities, first, &multiplayer::EntityView::id);
	TESTEQUALS(motion != moving->entities.end(), true);
	TESTEQUALS(motion->position.back().val().ne > motion->position.front().val().ne, true);

	match.advance(time::time_t{20});
	const auto encountered = match.view(1);
	const auto enemy = std::ranges::find(encountered->entities, first, &multiplayer::EntityView::id);
	TESTEQUALS(enemy != encountered->entities.end(), true);
	TESTEQUALS(enemy->position.size(), 1u);
	TESTEQUALS(enemy->facing.size(), 1u);
	TESTEQUALS(match.submit_move(0, {2, first, {3, 5, 0}}), true);
	match.advance(time::time_t{21});
	const auto returning = match.view(0);
	const auto return_motion = std::ranges::find(returning->entities, first, &multiplayer::EntityView::id);
	TESTEQUALS(return_motion != returning->entities.end(), true);
	TESTEQUALS(return_motion->position.back().val().ne < return_motion->position.front().val().ne, true);
	match.advance(time::time_t{40});
	TESTEQUALS(contains(*match.view(1), first), false);
	TESTEQUALS(contains(*encountered, first), true);
	TESTEQUALS(contains(*initial, first), true);
}

} // namespace openage::gamestate::tests
