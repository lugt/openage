// Copyright 2014-2023 the openage authors. See copying.md for legal info.

#include "audio_manager.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSink>
#include <QCoreApplication>
#include <QIODevice>
#include <QMediaDevices>

#include "../error/error.h"
#include "../log/log.h"
#include "../util/misc.h"
#include "error.h"
#include "hash_functions.h"
#include "resource.h"


namespace openage {
namespace audio {

namespace {

/**
 * Pull-mode QIODevice that feeds mixed 48 kHz Int16 stereo PCM from
 * AudioManager into Qt6's QAudioSink.
 */
class AudioStreamDevice final : public QIODevice {
public:
	explicit AudioStreamDevice(AudioManager *manager) :
		manager{manager} {}

	bool isSequential() const override {
		return true;
	}

	qint64 bytesAvailable() const override {
		return 16384 + QIODevice::bytesAvailable();
	}

protected:
	qint64 readData(char *data, qint64 maxlen) override {
		if (data == nullptr or maxlen <= 0 or this->manager == nullptr) {
			return 0;
		}
		int sample_count = static_cast<int>(maxlen / static_cast<qint64>(sizeof(int16_t)));
		sample_count &= ~1; // keep stereo L/R pairs aligned
		if (sample_count <= 0) {
			return 0;
		}
		this->manager->audio_callback(reinterpret_cast<int16_t *>(data), sample_count);
		return static_cast<qint64>(sample_count) * static_cast<qint64>(sizeof(int16_t));
	}

	qint64 writeData(const char * /*data*/, qint64 /*len*/) override {
		return 0;
	}

private:
	AudioManager *manager;
};

int32_t clamp_volume_to_fixed(float volume) {
	float clamped = std::clamp(volume, 0.0f, 1.0f);
	return static_cast<int32_t>(std::lround(clamped * 256.0f));
}

} // namespace

AudioManager::AudioManager(const std::shared_ptr<job::JobManager> &job_manager,
                           const std::string &device_name) :
	available{false},
	job_manager{job_manager},
	device_name{device_name},
	device_format{std::make_shared<QAudioFormat>()},
	device{nullptr},
	audio_sink{nullptr},
	stream_device{nullptr},
	mix_buffer(16384, 0),
	master_volume{256},
	muted{false} {
	// initialize playing sounds vectors and default category volumes
	using sound_vector = std::vector<std::shared_ptr<SoundImpl>>;
	this->playing_sounds.insert({category_t::GAME, sound_vector{}});
	this->playing_sounds.insert({category_t::INTERFACE, sound_vector{}});
	this->playing_sounds.insert({category_t::MUSIC, sound_vector{}});
	this->playing_sounds.insert({category_t::TAUNT, sound_vector{}});

	this->category_volumes.insert({category_t::GAME, 224});
	this->category_volumes.insert({category_t::INTERFACE, 224});
	this->category_volumes.insert({category_t::MUSIC, 144});
	this->category_volumes.insert({category_t::TAUNT, 240});

	// set desired audio output format (matches Opus 48 kHz stereo output)
	this->device_format->setSampleRate(48000);
	this->device_format->setSampleFormat(QAudioFormat::SampleFormat::Int16);
	this->device_format->setChannelCount(2);

	if (QCoreApplication::instance() == nullptr) {
		log::log(MSG(warn) << "Qt application not initialized; audio output disabled.");
		return;
	}

	// find the device with the given name
	if (not device_name.empty()) {
		for (auto &candidate : QMediaDevices::audioOutputs()) {
			if (candidate.description().toStdString() == device_name) {
				this->device = std::make_shared<QAudioDevice>(candidate);
				break;
			}
		}
	}

	// select the default device if no specific name was requested or found
	if (not this->device) {
		auto default_dev = QMediaDevices::defaultAudioOutput();
		if (default_dev.isNull()) {
			log::log(MSG(warn) << "No audio output device available; audio disabled.");
			return;
		}
		this->device = std::make_shared<QAudioDevice>(default_dev);
	}

	if (not this->device->isFormatSupported(*this->device_format)) {
		log::log(MSG(err) << "Audio device does not support 48 kHz stereo Int16 format!");
		return;
	}

	// create audio sink and connect pull-mode stream device
	this->audio_sink = std::make_shared<QAudioSink>(*this->device, *this->device_format);
	this->audio_sink->setBufferSize(16384);
	this->stream_device = std::make_unique<AudioStreamDevice>(this);
	this->stream_device->open(QIODevice::ReadOnly);

	this->available = true;
	this->audio_sink->start(this->stream_device.get());

	log::log(MSG(info) << "Using audio device: "
	                   << this->device->description().toStdString()
	                   << " [sample rate=" << this->device_format->sampleRate()
	                   << ", format=" << this->device_format->sampleFormat()
	                   << ", channels=" << this->device_format->channelCount()
	                   << ", bytesPerSample=" << this->device_format->bytesPerSample()
	                   << "]");
}

AudioManager::~AudioManager() {
	if (this->audio_sink) {
		this->audio_sink->stop();
	}
	if (this->stream_device and this->stream_device->isOpen()) {
		this->stream_device->close();
	}
}

void AudioManager::load_resources(const std::vector<resource_def> &sound_files) {
	if (not this->available) {
		return;
	}

	for (const auto &sound_file : sound_files) {
		this->load_resource(sound_file);
	}
}

void AudioManager::load_resource(const resource_def &sound_file) {
	if (not this->available) {
		return;
	}

	auto key = std::make_tuple(sound_file.category, sound_file.id);
	{
		std::lock_guard<std::mutex> lock{this->mutex};
		if (this->resources.find(key) != std::end(this->resources)) {
			return;
		}
	}

	auto resource = Resource::create_resource(this, sound_file);
	std::lock_guard<std::mutex> lock{this->mutex};
	this->resources.emplace(key, std::move(resource));
}

bool AudioManager::has_resource(category_t category, int id) const {
	std::lock_guard<std::mutex> lock{this->mutex};
	return this->resources.find(std::make_tuple(category, id)) != std::end(this->resources);
}

Sound AudioManager::get_sound(category_t category, int id) {
	if (not this->available) {
		throw error::Error{MSG(err) << "audio manager not available, "
		                            << "but sound was requested!"};
	}

	std::shared_ptr<Resource> res;
	{
		std::lock_guard<std::mutex> lock{this->mutex};
		auto resource = this->resources.find(std::make_tuple(category, id));
		if (resource == std::end(this->resources)) {
			throw audio::Error{
				MSG(err) << "Sound resource does not exist: "
				            "category="
				         << category << ", "
				         << "id=" << id};
		}
		res = resource->second;
	}

	auto sound_impl = std::make_shared<SoundImpl>(res);
	return Sound{this, sound_impl};
}

void AudioManager::stop_category(category_t category) {
	std::lock_guard<std::mutex> lock{this->mutex};
	auto it = this->playing_sounds.find(category);
	if (it == std::end(this->playing_sounds)) {
		return;
	}
	for (auto &sound : it->second) {
		sound->playing = false;
		sound->offset = 0;
		if (sound->in_use) {
			sound->resource->stop_using();
			sound->in_use = false;
		}
	}
	it->second.clear();
}

size_t AudioManager::active_sound_count(category_t category) const {
	std::lock_guard<std::mutex> lock{this->mutex};
	auto it = this->playing_sounds.find(category);
	if (it == std::end(this->playing_sounds)) {
		return 0;
	}
	return it->second.size();
}

void AudioManager::set_master_volume(float volume) {
	std::lock_guard<std::mutex> lock{this->mutex};
	this->master_volume = clamp_volume_to_fixed(volume);
}

float AudioManager::get_master_volume() const {
	std::lock_guard<std::mutex> lock{this->mutex};
	return static_cast<float>(this->master_volume) / 256.0f;
}

void AudioManager::set_category_volume(category_t category, float volume) {
	std::lock_guard<std::mutex> lock{this->mutex};
	this->category_volumes[category] = clamp_volume_to_fixed(volume);
}

float AudioManager::get_category_volume(category_t category) const {
	std::lock_guard<std::mutex> lock{this->mutex};
	auto it = this->category_volumes.find(category);
	if (it == std::end(this->category_volumes)) {
		return 1.0f;
	}
	return static_cast<float>(it->second) / 256.0f;
}

void AudioManager::set_muted(bool muted) {
	std::lock_guard<std::mutex> lock{this->mutex};
	this->muted = muted;
}

bool AudioManager::is_muted() const {
	std::lock_guard<std::mutex> lock{this->mutex};
	return this->muted;
}


void AudioManager::audio_callback(int16_t *stream, int length) {
	if (stream == nullptr or length <= 0) {
		return;
	}
	length &= ~1; // enforce stereo sample pair alignment
	if (length <= 0) {
		return;
	}

	std::lock_guard<std::mutex> lock{this->mutex};
	if (static_cast<size_t>(length) > this->mix_buffer.size()) {
		this->mix_buffer.resize(static_cast<size_t>(length), 0);
	}
	std::fill_n(this->mix_buffer.data(), length, 0);

	// iterate over all categories
	for (auto &entry : this->playing_sounds) {
		auto &playing_list = entry.second;
		int32_t cat_vol = 256;
		auto vol_it = this->category_volumes.find(entry.first);
		if (vol_it != std::end(this->category_volumes)) {
			cat_vol = vol_it->second;
		}
		int32_t gain_scale = this->muted ? 0 : ((cat_vol * this->master_volume) >> 8);

		// iterate over all sounds in one category
		for (size_t i = 0; i < playing_list.size(); i++) {
			auto &sound = playing_list[i];
			bool sound_finished = false;
			try {
				sound_finished = sound->mix_audio(this->mix_buffer.data(), length, gain_scale);
			}
			catch (const std::exception &e) {
				log::log(MSG(warn) << "Audio mix error (stopping sound): " << e.what());
				sound->playing = false;
				if (sound->in_use) {
					sound->resource->stop_using();
					sound->in_use = false;
				}
				sound_finished = true;
			}
			// if the sound is finished, remove it from the playing list
			if (sound_finished) {
				util::vector_remove_swap_end(playing_list, i);
				i--;
			}
		}
	}

	// write the mix buffer to the output stream and clamp to Int16 range
	if (this->muted or this->master_volume == 0) {
		std::memset(stream, 0, static_cast<size_t>(length) * sizeof(int16_t));
		return;
	}

	for (int i = 0; i < length; i++) {
		auto value = this->mix_buffer[i] / 256;
		if (value > 32767) {
			value = 32767;
		}
		else if (value < -32768) {
			value = -32768;
		}
		stream[i] = static_cast<int16_t>(value);
	}
}

void AudioManager::add_sound(const std::shared_ptr<SoundImpl> &sound) {
	ENSURE(sound != nullptr, "AudioManager::add_sound called with null sound");
	std::lock_guard<std::mutex> lock{this->mutex};
	auto category = sound->get_category();
	auto list_it = this->playing_sounds.find(category);
	ENSURE(list_it != std::end(this->playing_sounds), "AudioManager: unknown sound category");
	auto &playing_list = list_it->second;
	for (const auto &existing : playing_list) {
		if (existing == sound) {
			return;
		}
	}
	playing_list.push_back(sound);
}

void AudioManager::remove_sound(const std::shared_ptr<SoundImpl> &sound) {
	ENSURE(sound != nullptr, "AudioManager::remove_sound called with null sound");
	std::lock_guard<std::mutex> lock{this->mutex};
	auto category = sound->get_category();
	auto list_it = this->playing_sounds.find(category);
	ENSURE(list_it != std::end(this->playing_sounds), "AudioManager: unknown sound category");
	auto &playing_list = list_it->second;

	for (size_t i = 0; i < playing_list.size(); i++) {
		if (playing_list[i] == sound) {
			util::vector_remove_swap_end(playing_list, i);
			break;
		}
	}
}

const std::shared_ptr<QAudioFormat> &AudioManager::get_device_spec() const {
	return this->device_format;
}

const std::shared_ptr<job::JobManager> &AudioManager::get_job_manager() const {
	return this->job_manager;
}

bool AudioManager::is_available() const {
	return this->available;
}


std::vector<std::string> AudioManager::get_devices() {
	auto devices = QMediaDevices::audioOutputs();

	std::vector<std::string> device_list;
	device_list.reserve(devices.size());

	for (auto &device : devices) {
		device_list.emplace_back(device.description().toStdString());
	}

	return device_list;
}

std::string AudioManager::get_default_device() {
	return QMediaDevices::defaultAudioOutput().description().toStdString();
}

} // namespace audio
} // namespace openage
