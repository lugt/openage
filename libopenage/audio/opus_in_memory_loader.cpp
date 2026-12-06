// Copyright 2014-2019 the openage authors. See copying.md for legal info.

#include "opus_in_memory_loader.h"

#include <opus/opusfile.h>
#include <string>

#include "error.h"
#include "opus_loading.h"
#include "../error/error.h"
#include "../log/log.h"


namespace openage {
namespace audio {

OpusInMemoryLoader::OpusInMemoryLoader(const util::Path &path)
	:
	InMemoryLoader{path} {}


pcm_data_t OpusInMemoryLoader::get_resource() {

	// open the opus file
	opus_file_t op_file = open_opus_file(this->path);

	auto op_channels = op_channel_count(op_file.handle.get(), -1);
	if (op_channels != 1 and op_channels != 2) {
		throw audio::Error{
			ERR << "Unsupported opus channel count " << op_channels
			    << " in " << this->path};
	}

	auto pcm_length = op_pcm_total(op_file.handle.get(), -1);
	// the stream is not seekable
	if (pcm_length < 0) {
		throw audio::Error{ERR << "Opus file is not seekable"};
	}
	if (pcm_length == 0) {
		return {};
	}

	// calculate pcm buffer size depending on the number of channels
	// if the opus file only had one channel, the pcm buffer size must be
	// doubled
	size_t length = static_cast<size_t>(pcm_length) * 2;
	pcm_data_t buffer(length, 0);

	// read data from opus file
	size_t position = 0;
	while (position < length) {
		int samples_read = op_read(
			op_file.handle.get(),
			buffer.data() + position,
			static_cast<int>(length - position),
			nullptr
		);

		if (samples_read == OP_HOLE) {
			continue;
		}
		if (samples_read < 0) {
			throw audio::Error{
				ERR << "Failed to read from opus file: errorcode=" << samples_read
			};
		}
		else if (samples_read == 0) {
			break;
		}

		position += static_cast<size_t>(samples_read) * static_cast<size_t>(op_channels);
	}

	ENSURE(position <= length, "OpusInMemoryLoader: decoded samples exceeded buffer length");

	// convert from mono to stereo
	if (op_channels == 1) {
		for (size_t i = static_cast<size_t>(pcm_length); i-- > 0;) {
			auto value = buffer[i];
			buffer[i * 2 + 1] = value;
			buffer[i * 2] = value;
		}
	}

	return buffer;
}

}} // openage::audio
