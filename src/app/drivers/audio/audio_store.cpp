/*
  audio_store.cpp - Persistent I2SConfig profiles in the audio driver's own file

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file audio_store.cpp
 * @brief Fixed little-endian payload of two 23-byte profiles, transmit first, then the two
 * 32-byte HTTPS stream fingerprints.
 */
#include "drivers/audio/audio_store.h"

#include "core/storage/record_file.h"

#include <algorithm>

namespace newmota::audio {
namespace {
AudioSettings cached;

void encode_profile(std::uint8_t* out, const I2sProfileSettings& p) {
    out[0] = p.present ? 1U : 0U;
    out[1] = p.mode;
    out[2] = p.role;
    out[3] = p.msb_right;
    out[4] = p.pdm_pcm ? 1U : 0U;
    out[5] = p.sample_bits;
    out[6] = p.slot_bits;
    put_le(out + 7, p.sample_rate, 4);
    put_le(out + 11, p.slot_mask, 2);
    put_le(out + 13, p.dma_frames, 2);
    put_le(out + 15, p.pdm_clock, 2);
    out[17] = p.framing;
    put_le(out + 18, p.gain, 2);
    out[20] = p.ws_width;
    out[21] = p.tuning_flags;
    out[22] = p.dma_descriptors;
}

/** @brief False when a flag is not 0/1 or a present profile is invalid. */
bool decode_profile(const std::uint8_t* in, I2sProfileSettings& p) {
    if (in[0] > 1U || in[4] > 1U)
        return false;
    p.present = in[0] != 0U;
    p.mode = in[1];
    p.role = in[2];
    p.msb_right = in[3];
    p.pdm_pcm = in[4] != 0U;
    p.sample_bits = in[5];
    p.slot_bits = in[6];
    p.sample_rate = get_le(in + 7, 4);
    p.slot_mask = static_cast<std::uint16_t>(get_le(in + 11, 2));
    p.dma_frames = static_cast<std::uint16_t>(get_le(in + 13, 2));
    p.pdm_clock = static_cast<std::uint16_t>(get_le(in + 15, 2));
    p.framing = in[17];
    p.gain = static_cast<std::uint16_t>(get_le(in + 18, 2));
    p.ws_width = in[20];
    p.tuning_flags = in[21];
    p.dma_descriptors = in[22];
    return !p.present || p.valid();
}

bool decode(const std::uint8_t* payload, AudioSettings& settings) {
    AudioSettings decoded;
    if (!decode_profile(payload, decoded.transmit) ||
        !decode_profile(payload + AudioSettings::kProfileEncodedSize, decoded.receive) ||
        !decoded.valid())
        return false;
    const auto* pins = payload + 2 * AudioSettings::kProfileEncodedSize;
    for (auto& slot : decoded.tls_fingerprints) {
        std::copy_n(pins, slot.size(), slot.begin());
        pins += slot.size();
    }
    settings = decoded;
    return true;
}

using Buffer = RecordBuffer<AudioSettings::kRecordSize>;

constexpr RecordSpec kSpec{"/.newmota/audio", {'N', 'M', 'A', 'U'}, 1, RecordClass::config,
    AudioSettings::kRecordSize, [](const std::uint8_t* const payload, std::size_t, void*) {
        AudioSettings settings;
        return decode(payload, settings);
    }};
OwnedRecord stored{kSpec};

void encode(std::uint8_t* const payload, const AudioSettings& settings) {
    encode_profile(payload, settings.transmit);
    encode_profile(payload + AudioSettings::kProfileEncodedSize, settings.receive);
    auto* pins = payload + 2 * AudioSettings::kProfileEncodedSize;
    for (const auto& slot : settings.tls_fingerprints) {
        std::copy_n(slot.begin(), slot.size(), pins);
        pins += slot.size();
    }
}

} // namespace

void initialize_store() {
    Buffer buffer;
    if (stored.load(buffer))
        (void)decode(buffer.payload(), cached);
}

const AudioSettings& stored_settings() {
    return cached;
}

bool store_settings(const AudioSettings& settings) {
    if (!settings.valid())
        return false;
    Buffer buffer;
    encode(buffer.payload(), settings);
    if (!stored.save(buffer))
        return false;
    cached = settings;
    return true;
}
} // namespace newmota::audio
