// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

#include <QBackingStore>
#include <QDataStream>
#include <QElapsedTimer>
#include <QExposeEvent>
#include <QGuiApplication>
#include <QHostAddress>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QTcpSocket>
#include <QTimer>
#include <QWindow>

#include "coord/phys.h"
#include "curve/keyframe.h"
#include "error/error.h"
#include "gamestate/types.h"
#include "gamestate/visibility.h"
#include "testing/testing.h"
#include "time/time.h"

export module openage.presenter.multiplayer_client;

import openage.gamestate.multiplayer;

namespace openage::presenter {

namespace {

using namespace gamestate::multiplayer;

constexpr quint32 max_snapshot = 16 * 1024 * 1024;

QPointF sample_position(const EntityView &entity, time::time_t at) {
	const auto next = std::ranges::upper_bound(entity.position, at, {}, &curve::Keyframe<coord::phys3>::time);
	const auto previous = next == entity.position.begin() ? next : next - 1;
	auto point = [](const auto &frame) {
		return QPointF{frame.val().ne.to_double(), frame.val().se.to_double()};
	};
	if (next == entity.position.end() or next == previous) {
		return point(*previous);
	}
	const auto fraction = (at - previous->time()).to_double() / (next->time() - previous->time()).to_double();
	return point(*previous) + fraction * (point(*next) - point(*previous));
}

class MultiplayerWindow final : public QWindow {
public:
	MultiplayerWindow(quint16 port, quint8 seat, bool exercise_input) :
		backing_store{this},
		seat{seat},
		exercise_input{exercise_input} {
		this->setTitle(QStringLiteral("openage Multiplayer · Seat %1").arg(seat + 1));
		this->setSurfaceType(QSurface::RasterSurface);
		this->resize(680, 720);
		this->setMinimumSize({360, 390});
		connect(&this->socket, &QTcpSocket::connected, this, [this] {
			this->socket.write(encode_join(this->seat));
			this->status = QStringLiteral("Waiting for the first view");
		});
		connect(&this->socket, &QTcpSocket::readyRead, this, [this] { this->receive(); });
		connect(&this->socket, &QTcpSocket::disconnected, this, [this] {
			this->status = QStringLiteral("Disconnected");
			this->selection.reset();
		});
		connect(&this->socket, &QTcpSocket::errorOccurred, this, [this] {
			this->status = this->socket.errorString();
		});
		connect(&this->repaint_timer, &QTimer::timeout, this, [this] { this->paint(); });
		this->repaint_timer.start(16);
		this->socket.connectToHost(QHostAddress::LocalHost, port);
		if (this->exercise_input) {
			QTimer::singleShot(8000, this, [] { QCoreApplication::exit(1); });
		}
	}

protected:
	void exposeEvent(QExposeEvent *) override {
		this->paint();
	}

	void resizeEvent(QResizeEvent *event) override {
		this->backing_store.resize(event->size());
		this->paint();
	}

	void mousePressEvent(QMouseEvent *event) override {
		if (not this->view or not this->board().contains(event->position())
		    or this->socket.state() != QAbstractSocket::ConnectedState) {
			return;
		}
		if (event->button() == Qt::LeftButton) {
			this->selection.reset();
			const auto at = this->sample_time();
			double closest = 18;
			for (const auto &entity : this->view->entities) {
				if (entity.owner == this->seat) {
					const auto delta = this->project(sample_position(entity, at)) - event->position();
					const auto distance = std::hypot(delta.x(), delta.y());
					if (distance < closest) {
						closest = distance;
						this->selection = entity.id;
					}
				}
			}
		}
		else if (event->button() == Qt::RightButton and this->selection) {
			const auto offset = event->position() - this->board().topLeft();
			const auto ne = std::floor(offset.x() / this->tile_size()) + 0.5;
			const auto se = std::floor(offset.y() / this->tile_size()) + 0.5;
			this->socket.write(encode_move({++this->sequence, *this->selection, {ne, se, 0}}));
			this->status = QStringLiteral("Move sent");
		}
	}

private:
	void receive() {
		this->input.append(this->socket.readAll());
		while (this->input.size() >= 4) {
			QDataStream header{this->input};
			quint32 length{};
			header >> length;
			if (length == 0 or length > max_snapshot) {
				this->protocol_error();
				return;
			}
			if (this->input.size() < qsizetype{4} + length) {
				return;
			}
			auto next = decode_view(this->input.mid(4, length));
			this->input.remove(0, qsizetype{4} + length);
			if (not next or (this->view and (next->revision <= this->view->revision or next->at <= this->view->at))) {
				this->protocol_error();
				return;
			}
			this->apply_view(std::move(*next));
		}
	}

	void protocol_error() {
		this->socket.abort();
		this->status = QStringLiteral("Invalid snapshot from host");
	}

	void apply_view(SeatView next) {
		const bool first_view = not this->view;
		if (first_view) {
			this->status = QStringLiteral("Connected");
		}
		for (const auto &result : next.move_results) {
			if (result.sequence == this->sequence) {
				this->status = result.accepted ? QStringLiteral("Move accepted") : QStringLiteral("Move rejected");
				if (this->exercise_input) {
					QCoreApplication::exit(result.accepted ? 0 : 1);
				}
			}
		}
		if (this->selection and not std::ranges::any_of(next.entities, [this](const auto &entity) {
			    return entity.id == *this->selection and entity.owner == this->seat;
		    })) {
			this->selection.reset();
		}
		this->view = std::move(next);
		this->received.start();
		if (first_view and this->exercise_input) {
			QTimer::singleShot(0, this, [this] { this->exercise_demo_input(); });
		}
	}

	void exercise_demo_input() {
		if (this->view->entities.size() != 1 or this->view->entities.front().owner != this->seat) {
			QCoreApplication::exit(1);
			return;
		}
		const auto click = [this](QPointF position, Qt::MouseButton button) {
			QMouseEvent event{QEvent::MouseButtonPress, position, this->mapToGlobal(position.toPoint()),
			                  button, button, Qt::NoModifier};
			QCoreApplication::sendEvent(this, &event);
		};
		click(this->project(sample_position(this->view->entities.front(), this->sample_time())), Qt::LeftButton);
		click(this->project({this->seat == 0 ? 9.5 : 7.5, 5.5}), Qt::RightButton);
	}

	time::time_t sample_time() const {
		const auto elapsed = std::min<qint64>(this->received.elapsed(), 100);
		return this->view->at + time::time_t::from_double(elapsed / 1000.0);
	}

	double tile_size() const {
		return std::min((this->width() - 40.0) / this->view->width, (this->height() - 126.0) / this->view->height);
	}

	QRectF board() const {
		const auto width = this->view->width * this->tile_size();
		return {(this->width() - width) / 2, 86, width, this->tile_size() * this->view->height};
	}

	QPointF project(QPointF position) const {
		return this->board().topLeft() + this->tile_size() * position;
	}

	void paint() {
		if (not this->isExposed() or this->size().isEmpty()) {
			return;
		}
		const QRect region{QPoint{}, this->size()};
		this->backing_store.beginPaint(region);
		{
			QPainter painter{this->backing_store.paintDevice()};
			painter.fillRect(region, QColor{0x17, 0x20, 0x1e});
			painter.setPen(QColor{0xf1, 0xe8, 0xd7});
			auto font = painter.font();
			font.setPointSize(18);
			font.setBold(true);
			painter.setFont(font);
			painter.drawText(QPointF{20, 33}, QStringLiteral("Seat %1").arg(this->seat + 1));
			font.setPointSize(11);
			font.setBold(false);
			painter.setFont(font);
			painter.drawText(QPointF{20, 60}, this->status);
			painter.drawText(QPointF{20, double(this->height() - 16)}, QStringLiteral("Left click to select  ·  Right click to move"));
			if (this->view) {
				this->paint_board(painter);
			}
		}
		this->backing_store.endPaint();
		this->backing_store.flush(region);
	}

	void paint_board(QPainter &painter) const {
		const auto scale = this->tile_size();
		const auto area = this->board();
		for (size_t se = 0; se < this->view->height; ++se) {
			for (size_t ne = 0; ne < this->view->width; ++ne) {
				const auto tile = this->view->tiles[se * this->view->width + ne];
				const auto color = tile == gamestate::TileVisibility::Unexplored ? QColor{0x0e, 0x16, 0x15}
				                 : tile == gamestate::TileVisibility::Explored ? QColor{0x34, 0x45, 0x36}
				                                                               : QColor{0x60, 0x79, 0x53};
				painter.fillRect(QRectF{area.x() + ne * scale, area.y() + se * scale, scale, scale}, color);
			}
		}
		painter.setClipRect(area);
		painter.setRenderHint(QPainter::Antialiasing);
		const auto at = this->sample_time();
		for (const auto &entity : this->view->entities) {
			const auto center = this->project(sample_position(entity, at));
			const bool owned = entity.owner == this->seat;
			painter.setPen(QPen{this->selection == entity.id ? QColor{0xff, 0xe4, 0xa0} : QColor{0x17, 0x20, 0x1e}, 2});
			painter.setBrush(owned ? QColor{0x83, 0xc7, 0xf0} : QColor{0xec, 0x9c, 0x80});
			painter.drawEllipse(center, 8, 8);

			const auto facing = std::ranges::upper_bound(entity.facing, at, {}, &curve::Keyframe<coord::phys_angle_t>::time);
			const auto angle = (facing == entity.facing.begin() ? facing : facing - 1)->val().to_double();
			const auto radians = angle * std::acos(-1.0) / 180.0;
			painter.drawLine(center, center + QPointF{8 * std::cos(radians), 8 * std::sin(radians)});
		}
	}

	QBackingStore backing_store;
	QTcpSocket socket;
	QTimer repaint_timer;
	QElapsedTimer received;
	QByteArray input;
	QString status{QStringLiteral("Connecting…")};
	std::optional<SeatView> view;
	std::optional<gamestate::entity_id_t> selection;
	uint64_t sequence{};
	quint8 seat;
	bool exercise_input;
};

void run_multiplayer_client(bool exercise_input) {
	bool port_ok{}, seat_ok{};
	const int port = qEnvironmentVariableIntValue("OPENAGE_MULTIPLAYER_PORT", &port_ok);
	const int seat = qEnvironmentVariableIntValue("OPENAGE_MULTIPLAYER_SEAT", &seat_ok);
	ENSURE(port_ok and port > 0 and port <= 65535 and seat_ok and seat >= 0 and seat <= 1,
	       "Set OPENAGE_MULTIPLAYER_PORT to the host port and OPENAGE_MULTIPLAYER_SEAT to 0 or 1");
	char name[] = "openage-multiplayer-client";
	char *argv[]{name, nullptr};
	int argc = 1;
	QGuiApplication application{argc, argv};
	MultiplayerWindow window{static_cast<quint16>(port), static_cast<quint8>(seat), exercise_input};
	window.show();
	ENSURE(application.exec() == 0, "Multiplayer client did not receive a successful move result");
}

} // namespace

export extern "C++" void multiplayer_client_demo() {
	run_multiplayer_client(false);
}

export extern "C++" void multiplayer_client_input_demo() {
	run_multiplayer_client(true);
}

export extern "C++" void multiplayer_client_curve() {
	const EntityView entity{0, 0, {{time::time_t{1}, {2, 4, 0}}, {time::time_t{2}, {4, 6, 0}}}, {}};
	const auto between = sample_position(entity, time::time_t::from_double(1.5));
	TESTEQUALS(between.x(), 3.0);
	TESTEQUALS(between.y(), 5.0);
	TESTEQUALS(sample_position(entity, time::time_t{3}).x(), 4.0);
}

} // namespace openage::presenter
