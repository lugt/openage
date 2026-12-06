// Copyright 2026+ the openage authors. See copying.md for legal info.

module;

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <string_view>

#include "gamestate/types.h"

export module openage.gamestate.ai.telemetry;

import openage.gamestate.ai.types;

namespace openage::gamestate::ai {
namespace {

std::string json_escape(std::string_view input) {
	std::string out;
	out.reserve(input.size() + 4);
	for (const char ch : input) {
		switch (ch) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			out.push_back(ch);
			break;
		}
	}
	return out;
}

} // namespace
} // namespace openage::gamestate::ai

export namespace openage::gamestate::ai {

/** CPU time consumed by the current thread in microseconds, when available. */
int64_t thread_cpu_us() {
#if defined(_WIN32)
	FILETIME creation{}, exit{}, kernel{}, user{};
	if (GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) {
		const auto ticks = [](const FILETIME &time) {
			return (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
		};
		return static_cast<int64_t>((ticks(kernel) + ticks(user)) / 10);
	}
#elif defined(CLOCK_THREAD_CPUTIME_ID)
	timespec sample{};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &sample) == 0) {
		return static_cast<int64_t>(sample.tv_sec) * 1000000 + sample.tv_nsec / 1000;
	}
#endif
	return -1;
}

int64_t elapsed_cpu_us(int64_t started) {
	if (started < 0) {
		return -1;
	}
	const auto now = thread_cpu_us();
	return now < started ? -1 : now - started;
}

enum class PerfPhase : size_t {
	SyncWorld = 0,
	Observe,
	ThreatMission,
	StrategyEscrow,
	EconomyGather,
	Build,
	Military,
	Submit,
	Count,
};

std::string_view phase_name(PerfPhase phase) {
	switch (phase) {
	case PerfPhase::SyncWorld:
		return "sync_world";
	case PerfPhase::Observe:
		return "observe";
	case PerfPhase::ThreatMission:
		return "threat_mission";
	case PerfPhase::StrategyEscrow:
		return "strategy_escrow";
	case PerfPhase::EconomyGather:
		return "economy_gather";
	case PerfPhase::Build:
		return "build";
	case PerfPhase::Military:
		return "military";
	case PerfPhase::Submit:
		return "submit";
	case PerfPhase::Count:
		break;
	}
	return "unknown";
}

struct PhaseStats {
	static constexpr std::array<int64_t, 16> BUCKET_BOUNDS_US{
		10, 25, 50, 100, 250, 500, 1000, 2000,
		4000, 8000, 16000, 32000, 64000, 128000, 256000,
		std::numeric_limits<int64_t>::max(),
	};

	int64_t calls = 0;
	int64_t total_us = 0;
	int64_t max_us = 0;
	std::array<int64_t, 16> hist{};

	void record(int64_t us) {
		const int64_t clamped = std::max<int64_t>(0, us);
		++this->calls;
		this->total_us += clamped;
		this->max_us = std::max(this->max_us, clamped);
		for (size_t i = 0; i < BUCKET_BOUNDS_US.size(); ++i) {
			if (clamped < BUCKET_BOUNDS_US[i] or i + 1 == BUCKET_BOUNDS_US.size()) {
				++this->hist[i];
				break;
			}
		}
	}

	int64_t percentile_upper_us(double q) const {
		if (this->calls <= 0) {
			return 0;
		}
		const double clamped_q = std::clamp(q, 0.0, 1.0);
		const int64_t target = std::max<int64_t>(1, static_cast<int64_t>(std::ceil(clamped_q * static_cast<double>(this->calls))));
		int64_t cum = 0;
		for (size_t i = 0; i < this->hist.size(); ++i) {
			cum += this->hist[i];
			if (cum >= target) {
				if (i + 1 < this->hist.size()) {
					return BUCKET_BOUNDS_US[i];
				}
				return this->max_us;
			}
		}
		return this->max_us;
	}
};

class Telemetry {
public:
	class ScopedPhase {
	public:
		ScopedPhase(Telemetry &telemetry, PerfPhase phase) :
			telemetry{telemetry},
			phase{phase},
			started{std::chrono::steady_clock::now()},
			cpu_started{thread_cpu_us()} {}

		ScopedPhase(const ScopedPhase &) = delete;
		ScopedPhase &operator=(const ScopedPhase &) = delete;

		~ScopedPhase() {
			const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - this->started).count();
			this->telemetry.record_phase(this->phase, elapsed, elapsed_cpu_us(this->cpu_started));
		}

	private:
		Telemetry &telemetry;
		PerfPhase phase;
		std::chrono::steady_clock::time_point started;
		int64_t cpu_started;
	};

	Telemetry(player_id_t player, std::string strategy) :
		player{player}, strategy{std::move(strategy)} {}

	void record_phase(PerfPhase phase, int64_t us, int64_t cpu_us = -1) {
		const auto index = static_cast<size_t>(phase);
		this->phases[index].record(us);
		if (cpu_us >= 0) {
			this->phase_cpu[index].record(cpu_us);
		}
	}

	void record_invoke(int64_t us, int64_t cpu_us = -1) {
		if (cpu_us >= 0) {
			this->cpu.record(cpu_us);
		}
		const int64_t clamped = std::max<int64_t>(0, us);
		++this->invoke_calls;
		this->total_invoke_us += clamped;
		this->max_invoke_us = std::max(this->max_invoke_us, clamped);
		++this->window_calls;
		this->window_total_us += clamped;
		this->window_max_us = std::max(this->window_max_us, clamped);
	}

	void record_visibility_sync(bool recomputed) {
		if (recomputed) {
			++this->visibility_misses;
		}
		else {
			++this->visibility_hits;
		}
	}

	void record_economy_sync(bool recomputed) {
		if (recomputed) {
			++this->economy_misses;
		}
		else {
			++this->economy_hits;
		}
	}

	void record_observation(size_t owned_count, size_t visible_count) {
		this->owned_scanned += static_cast<int64_t>(owned_count);
		this->visible_scanned += static_cast<int64_t>(visible_count);
	}

	void record_proposal(const std::string &kind) {
		++this->orders_proposed;
		++this->proposed_by_kind[kind];
	}

	void record_dispatch(const std::string &kind, DispatchReason reason) {
		++this->rejected_by_reason[static_cast<size_t>(reason)];
		if (reason == DispatchReason::Accepted) {
			++this->dispatches_accepted;
			++this->accepted_by_kind[kind];
		}
		else {
			++this->dispatches_rejected;
		}
	}

	const PhaseStats &phase_stats(PerfPhase phase) const {
		return this->phases[static_cast<size_t>(phase)];
	}

	int64_t total_invokes() const { return this->invoke_calls; }
	int64_t total_us() const { return this->total_invoke_us; }
	int64_t max_us() const { return this->max_invoke_us; }
	int64_t vis_hits() const { return this->visibility_hits; }
	int64_t vis_misses() const { return this->visibility_misses; }
	int64_t econ_hits() const { return this->economy_hits; }
	int64_t econ_misses() const { return this->economy_misses; }
	int64_t proposed_count() const { return this->orders_proposed; }
	int64_t accepted_count() const { return this->dispatches_accepted; }
	int64_t rejected_count() const { return this->dispatches_rejected; }

	int64_t reason_count(DispatchReason reason) const {
		return this->rejected_by_reason[static_cast<size_t>(reason)];
	}

	std::string format_periodic_perf(int64_t orders_total) {
		const auto vis_total = this->visibility_hits + this->visibility_misses;
		const auto econ_total = this->economy_hits + this->economy_misses;
		const double vis_pct = vis_total > 0 ? 100.0 * static_cast<double>(this->visibility_hits) / static_cast<double>(vis_total) : 100.0;
		const double econ_pct = econ_total > 0 ? 100.0 * static_cast<double>(this->economy_hits) / static_cast<double>(econ_total) : 100.0;
		std::ostringstream out;
		out << std::fixed << std::setprecision(1)
		    << "[PERF] ai player=" << this->player << " strategy=" << this->strategy
		    << " calls=" << this->window_calls << " orders=" << orders_total
		    << " total_ms=" << this->window_total_us / 1000.0
		    << " max_ms=" << this->window_max_us / 1000.0
		    << " vis_hit=" << vis_pct << "% econ_hit=" << econ_pct
		    << "% rej=" << this->dispatches_rejected;
		this->window_calls = 0;
		this->window_total_us = 0;
		this->window_max_us = 0;
		return out.str();
	}

	std::string to_json() const {
		std::ostringstream out;
		out << "{\"player\":" << this->player
		    << ",\"strategy\":\"" << json_escape(this->strategy) << "\""
		    << ",\"invoke_calls\":" << this->invoke_calls
		    << ",\"total_us\":" << this->total_invoke_us
		    << ",\"max_us\":" << this->max_invoke_us
		    << ",\"cpu_samples\":" << this->cpu.calls
		    << ",\"cpu_total_us\":" << this->cpu.total_us
		    << ",\"cpu_max_us\":" << this->cpu.max_us
		    << ",\"visibility_hits\":" << this->visibility_hits
		    << ",\"visibility_misses\":" << this->visibility_misses
		    << ",\"economy_hits\":" << this->economy_hits
		    << ",\"economy_misses\":" << this->economy_misses
		    << ",\"owned_scanned\":" << this->owned_scanned
		    << ",\"visible_scanned\":" << this->visible_scanned
		    << ",\"orders_proposed\":" << this->orders_proposed
		    << ",\"dispatches_accepted\":" << this->dispatches_accepted
		    << ",\"dispatches_rejected\":" << this->dispatches_rejected
		    << ",\"phases\":{";
		for (size_t i = 0; i < static_cast<size_t>(PerfPhase::Count); ++i) {
			if (i > 0) {
				out << ",";
			}
			const auto p = static_cast<PerfPhase>(i);
			const auto &s = this->phases[i];
			out << "\"" << phase_name(p) << "\":{"
			    << "\"calls\":" << s.calls
			    << ",\"total_us\":" << s.total_us
			    << ",\"max_us\":" << s.max_us
			    << ",\"cpu_samples\":" << this->phase_cpu[i].calls
			    << ",\"cpu_total_us\":" << this->phase_cpu[i].total_us
			    << ",\"cpu_max_us\":" << this->phase_cpu[i].max_us
			    << ",\"p50_us\":" << s.percentile_upper_us(0.50)
			    << ",\"p95_us\":" << s.percentile_upper_us(0.95)
			    << ",\"p99_us\":" << s.percentile_upper_us(0.99) << "}";
		}
		out << "},\"proposed_by_kind\":{";
		bool first = true;
		for (const auto &[kind, count] : this->proposed_by_kind) {
			if (not first) {
				out << ",";
			}
			first = false;
			out << "\"" << json_escape(kind) << "\":" << count;
		}
		out << "},\"accepted_by_kind\":{";
		first = true;
		for (const auto &[kind, count] : this->accepted_by_kind) {
			if (not first) {
				out << ",";
			}
			first = false;
			out << "\"" << json_escape(kind) << "\":" << count;
		}
		out << "},\"rejected_by_reason\":{";
		first = true;
		for (size_t i = 0; i < static_cast<size_t>(DispatchReason::Count); ++i) {
			const auto count = this->rejected_by_reason[i];
			if (i == static_cast<size_t>(DispatchReason::Accepted) or count == 0) {
				continue;
			}
			if (not first) {
				out << ",";
			}
			first = false;
			out << "\"" << dispatch_reason_name(static_cast<DispatchReason>(i)) << "\":" << count;
		}
		out << "}}";
		return out.str();
	}

private:
	player_id_t player;
	std::string strategy;
	std::array<PhaseStats, static_cast<size_t>(PerfPhase::Count)> phases{};
	std::array<PhaseStats, static_cast<size_t>(PerfPhase::Count)> phase_cpu{};
	PhaseStats cpu;
	int64_t invoke_calls = 0;
	int64_t total_invoke_us = 0;
	int64_t max_invoke_us = 0;
	int64_t window_calls = 0;
	int64_t window_total_us = 0;
	int64_t window_max_us = 0;
	int64_t visibility_hits = 0;
	int64_t visibility_misses = 0;
	int64_t economy_hits = 0;
	int64_t economy_misses = 0;
	int64_t owned_scanned = 0;
	int64_t visible_scanned = 0;
	int64_t orders_proposed = 0;
	int64_t dispatches_accepted = 0;
	int64_t dispatches_rejected = 0;
	std::map<std::string, int64_t> proposed_by_kind;
	std::map<std::string, int64_t> accepted_by_kind;
	std::array<int64_t, static_cast<size_t>(DispatchReason::Count)> rejected_by_reason{};
};

} // namespace openage::gamestate::ai
