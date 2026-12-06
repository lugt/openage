// Copyright 2014-2019 the openage authors. See copying.md for legal info.

#include "opus_dynamic_loader.h"

#include <opus/opusfile.h>

#include "error.h"
#include "../error/error.h"
#include "../log/log.h"

namespace openage::audio {


OpusDynamicLoader::OpusDynamicLoader(const util::Path &path)
	:
	DynamicLoader{path},
	source{open_opus_file(path)} {

	// read channels from the opus file
	this->channels = op_channel_count(this->source.handle.get(), -1);
	if (this->channels != 1 and this->channels != 2) {
		throw audio::Error{
			ERR << "Unsupported opus channel count " << this->channels
			    << " in " << path};
	}

	int64_t pcm_length = op_pcm_total(this->source.handle.get(), -1);
	if (pcm_length < 0) {
		throw audio::Error{
			ERR << "Could not seek in "
			    << path << ": " << pcm_length};
	}

	this->length = static_cast<size_t>(pcm_length) * 2;
}


size_t OpusDynamicLoader::load_chunk(int16_t *chunk_buffer,
                                     size_t offset,
                                     size_t chunk_size) {
	ENSURE(chunk_buffer != nullptr, "OpusDynamicLoader::load_chunk called with null buffer");
	ENSURE((offset % 2) == 0, "OpusDynamicLoader::load_chunk offset must be stereo-sample aligned");
	ENSURE((chunk_size % 2) == 0, "OpusDynamicLoader::load_chunk chunk_size must be stereo-sample aligned");
	ENSURE(this->channels == 1 or this->channels == 2, "OpusDynamicLoader: invalid channel count");

	// if the requested offset is at or past the resource's length, or chunk_size is 0,
	// there is no chunk left to load
	if (chunk_size == 0 or offset >= this->length) {
		return 0;
	}

	// seek to the requested offset, the seek offset is given in samples
	// while the requested offset is given in int16_t values, so the division
	// by 2 is necessary
	auto pcm_offset = static_cast<int64_t>(offset / 2);

	int op_ret = op_pcm_seek(this->source.handle.get(), pcm_offset);
	if (op_ret == OP_EINVAL) {
		return 0;
	}
	if (op_ret < 0) {
		throw audio::Error{
			ERR << "Could not seek in " << this->path << ": " << op_ret
		};
	}

	// read a chunk from the requested offset
	// if the opus file is a mono source, we read chunk_size / 2 values and
	// convert it to stereo directly
	// if the opus file is a stereo source, we read chunk_size directly
	int read_num_values = static_cast<int>((chunk_size / 2) * static_cast<size_t>(this->channels));
	int read_count = 0;

	// loop as long as there are samples left to read
	while (read_count < read_num_values) {
		int samples_read = op_read(
			this->source.handle.get(),
			chunk_buffer + read_count,
			read_num_values - read_count,
			nullptr
		);

		if (samples_read == OP_HOLE) {
			// Non-fatal stream discontinuity; continue decoding next packet.
			continue;
		}
		// an error occurred
		if (samples_read < 0) {
			throw audio::Error{
				ERR << "Could not read from "
				    << this->path << ": " << samples_read
			};
		}
		// end of the resource
		else if (samples_read == 0) {
			break;
		}

		// increase read_count by the number of int16_t values that have been
		// read
		read_count += samples_read * this->channels;
	}

	// convert to stereo
	if (this->channels == 1) {
		ENSURE(static_cast<size_t>(read_count) * 2 <= chunk_size,
		       "OpusDynamicLoader: mono-to-stereo expansion would overflow chunk_buffer");
		for (int i = read_count - 1; i >= 0; i--) {
			auto value = chunk_buffer[i];
			chunk_buffer[i * 2 + 1] = value;
			chunk_buffer[i * 2] = value;
		}
	}

	return (static_cast<size_t>(read_count) * 2) / static_cast<size_t>(this->channels);
}

} // openage::audio
