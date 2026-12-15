// Copyright 2021-2023 the openage authors. See copying.md for legal info.

#include "layer_info.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "renderer/resources/animation/angle_info.h"
#include "renderer/resources/frame_timing.h"
#include "testing/testing.h"
#include "time/time.h"


namespace openage::renderer::resources {

LayerInfo::LayerInfo(std::vector<std::shared_ptr<AngleInfo>> &angles,
                     const display_mode mode,
                     const size_t position,
                     const float time_per_frame,
                     const float replay_delay) :
	mode{mode},
	position{position},
	time_per_frame{time_per_frame},
	replay_delay{replay_delay},
	angles{angles},
	frame_timing{nullptr} {
	if (this->angles.size() > 0) {
		// set frame timings by calculating when they appear in the animation sequence
		auto frame_count = this->angles[0]->get_frame_count();
		time::time_t t = 0;
		std::vector<time::time_t> keyframes;
		for (size_t i = 0; i < frame_count; ++i) {
			keyframes.push_back(t);
			t += this->time_per_frame;
		}
		auto total_time = frame_count * this->time_per_frame + this->replay_delay;
		this->frame_timing = std::make_shared<FrameTiming>(total_time, std::move(keyframes));
	}
}

display_mode LayerInfo::get_display_mode() const {
	return this->mode;
}

size_t LayerInfo::get_position() const {
	return this->position;
}

float LayerInfo::get_time_per_frame() const {
	return this->time_per_frame;
}

float LayerInfo::get_replay_delay() const {
	return this->replay_delay;
}

size_t LayerInfo::get_angle_count() const {
	return this->angles.size();
}

const std::shared_ptr<AngleInfo> &LayerInfo::get_angle(size_t idx) const {
	return this->angles.at(idx);
}

const std::shared_ptr<AngleInfo> &LayerInfo::get_direction_angle(float direction) const {
	if (this->angles.size() == 1) {
		// angle covers all directions
		return this->get_angle(0);
	}

	// Wrap direction periodically into [0, 360) instead of clamping out-of-range angles.
	direction = std::fmod(direction, 360.0f);
	if (direction < 0.0f) {
		direction += 360.0f;
	}

	// special case for front facing angle because values wrap
	// around at 360 degrees, e.g. 337,5 to 22,5
	if (direction >= this->angles.at(0)->get_angle_start()
	    or direction < this->angles.at(1)->get_angle_start()) {
		return this->get_angle(0);
	}

	// check if angles with index = angles.size() - 2 match
	// since they are ordered, we only need one comparison
	// (check if the NEXT angle start is larger than the supplied
	// direction)
	for (size_t i = 1; i < this->angles.size(); ++i) {
		if (direction < this->angles.at(i)->get_angle_start()) {
			return this->get_angle(i - 1);
		}
	}

	// last angle in the list is the only one remaining that could match
	return this->get_angle(this->angles.size() - 1);
}

const std::shared_ptr<FrameTiming> &LayerInfo::get_frame_timing() const {
	return this->frame_timing;
}


} // namespace openage::renderer::resources

namespace openage::renderer::tests {

void layer_direction_angle() {
	constexpr size_t facet_count = 42;
	std::vector<int> degrees;
	degrees.reserve(facet_count);
	for (size_t i = 0; i < facet_count; ++i) {
		degrees.push_back(static_cast<int>((270 + (i * 360) / facet_count) % 360));
	}
	std::sort(degrees.begin(), degrees.end());

	std::vector<std::shared_ptr<resources::AngleInfo>> angles;
	angles.reserve(facet_count);
	std::vector<std::shared_ptr<resources::FrameInfo>> dummy_frames{nullptr};
	int prev_deg = degrees.back();
	for (int deg : degrees) {
		float start = (prev_deg > deg)
			? std::fmod((static_cast<float>(prev_deg + deg) + 360.0f) * 0.5f, 360.0f)
			: static_cast<float>(prev_deg + deg) * 0.5f;
		angles.push_back(std::make_shared<resources::AngleInfo>(start, dummy_frames));
		prev_deg = deg;
	}

	resources::LayerInfo layer{angles, resources::display_mode::OFF, 0, 0.0f, 0.0f};
	for (int deg : degrees) {
		const auto selected = layer.get_direction_angle(static_cast<float>(deg));
		const auto idx = static_cast<size_t>(
			std::find(angles.begin(), angles.end(), selected) - angles.begin());
		TESTEQUALS(degrees.at(idx), deg);
	}

	// Out-of-range angles wrap periodically instead of clamping to angles[0].
	TESTEQUALS(layer.get_direction_angle(-90.0f), layer.get_direction_angle(270.0f));
	TESTEQUALS(layer.get_direction_angle(360.0f), layer.get_direction_angle(0.0f));
	TESTEQUALS(layer.get_direction_angle(360.0f + 270.0f), layer.get_direction_angle(270.0f));
	TESTEQUALS(layer.get_direction_angle(1948.0f), layer.get_direction_angle(std::fmod(1948.0f, 360.0f)));
}

} // namespace openage::renderer::tests
