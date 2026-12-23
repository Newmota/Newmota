/*
  i2s.cpp - I2S and internal audio codec of the BK7258

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file i2s.cpp
 * @brief External I2S and the chip's own DAC and microphone ADC, each on one circular DMA buffer.
 *
 * The SDK's drivers own power, clocks and registers (ap/middleware/driver/audio/aud and i2s); the
 * DMA buffers are kept here. A DMA channel repeats forever over its buffer and interrupts after
 * each page. The interrupt clears an output page that was played, so an output without data plays
 * silence.
 *
 * The codec runs from the 26 MHz crystal. Only the I2S driver uses the audio PLL, which it starts,
 * tunes to the sample rate and stops, so codec and I2S can run at once.
 */
#include "newmota/platform/i2s.h"

#include "pads.h"
#include "spinlock_guard.h"

#include <algorithm>
#include <array>
#include <cstring>

extern "C" {
#include <driver/aud_adc.h>
#include <driver/aud_dac.h>
#include <driver/dma.h>
#include <driver/i2s.h>
#include <os/mem.h>
#include <os/os.h>
#include <bk_general_dma.h>
}

namespace newmota::platform::i2s {
namespace {

using armino::map_pin;
using armino::release_pin;
using armino::SpinlockGuard;

/** @brief Two leases, so a microphone and a speaker session or codec and I2S can run together. */
constexpr std::uint8_t kPorts = 2;
constexpr std::uint32_t kPages = 4;
/** @brief Pages are whole multiples of this, which bounds the interrupt rate and keeps every
 * transfer length a multiple of the DMA's 32-bit words. */
constexpr std::uint32_t kPageFrameStep = 16;
/** @brief Frames converted under one lock, which holds off interrupts on this core. */
constexpr std::uint32_t kLockedFrames = 64;
/** @brief Silence that has to follow the last sample before the output counts as idle: more than
 * the peripheral's FIFO holds. */
constexpr std::uint32_t kDrainBytes = 256;
/** @brief Gains and settling time of the SDK's speaker and microphone streams
 * (ap/include/components/bk_audio/audio_streams, onboard_speaker_stream.c). */
constexpr std::uint8_t kDigitalGain = 0x2d;
constexpr std::uint8_t kDacAnalogGain = 0x0a;
constexpr std::uint32_t kDacSettleMs = 4;

/** @brief One direction. `page` is the page the DMA works on. */
struct Stream {
    std::uint8_t* buffer{};
    std::uint32_t page_bytes{}, bytes{};
    std::uint32_t page{};
    /** @brief Output: bytes to play, from the start of `page`. Input: unread bytes before it. */
    std::uint32_t queued{};
    std::uint32_t silence{}; // Output: silent bytes played since the last data, up to kDrainBytes.
    std::uint32_t frames{};  // Whole frames accepted or captured.
    std::uint32_t losses{};
    dma_id_t channel{DMA_ID_MAX};
    std::uint16_t user{};
    bool transmit{}, active{};
};

/** @brief The three fixed pad groups of ap/middleware/soc/bk7258_ap/soc/gpio_map.h. */
struct PadGroup {
    int clock;
    std::array<gpio_dev_t, 4> functions; // CLK, SYNC, DIN and DOUT on consecutive pads
    dma_dev_t tx, rx;
};

constexpr std::array<PadGroup, 3> kPadGroups{{
    {6, {GPIO_DEV_I2S1_CLK, GPIO_DEV_I2S1_SYNC, GPIO_DEV_I2S1_DIN, GPIO_DEV_I2S1_DOUT}, DMA_DEV_I2S,
        DMA_DEV_I2S_RX},
    {40, {GPIO_DEV_I2S2_CLK, GPIO_DEV_I2S2_SYNC, GPIO_DEV_I2S2_DIN, GPIO_DEV_I2S2_DOUT},
        DMA_DEV_I2S1, DMA_DEV_I2S1_RX},
    {44, {GPIO_DEV_I2S3_CLK, GPIO_DEV_I2S3_SYNC, GPIO_DEV_I2S3_DIN, GPIO_DEV_I2S3_DOUT},
        DMA_DEV_I2S2, DMA_DEV_I2S2_RX},
}};

struct Owner {
    Config config{};
    Stream tx{}, rx{};
    std::uint8_t group{};
    bool driver{}; // The SDK's I2S driver is set up.
    bool active{}; // Open, or not fully released.
};

std::array<Owner, kPorts> owners{};
SPINLOCK_SECTION volatile spinlock_t stream_lock = SPIN_LOCK_INIT;

struct NativeRate {
    std::uint32_t hertz;
    i2s_samp_rate_t selector;
    bool codec; // bk_aud_dac_set_samp_rate() and bk_aud_adc_set_samp_rate() know it too.
};

constexpr std::array<NativeRate, 11> kRates{{
    {8000, I2S_SAMP_RATE_8000, true},
    {11025, I2S_SAMP_RATE_11025, true},
    {12000, I2S_SAMP_RATE_12000, true},
    {16000, I2S_SAMP_RATE_16000, true},
    {22050, I2S_SAMP_RATE_22050, true},
    {24000, I2S_SAMP_RATE_24000, true},
    {32000, I2S_SAMP_RATE_32000, true},
    {44100, I2S_SAMP_RATE_44100, true},
    {48000, I2S_SAMP_RATE_48000, true},
    {88200, I2S_SAMP_RATE_88200, false},
    {96000, I2S_SAMP_RATE_96000, false},
}};

const NativeRate* native_rate(const std::uint32_t hertz) {
    for (const auto& rate : kRates)
        if (rate.hertz == hertz)
            return &rate;
    return nullptr;
}

int number(const PinId pin) {
    return pin.valid() ? int(pin.value()) : -1;
}

/** @brief Finds the pad group whose clock is BCLK and checks the other pads against it. */
const PadGroup* pad_group(const Config& c) {
    for (const auto& group : kPadGroups)
        if (number(c.bclk) == group.clock && number(c.ws) == group.clock + 1 &&
            (!c.din.valid() || number(c.din) == group.clock + 2) &&
            (!c.dout.valid() || number(c.dout) == group.clock + 3))
            return &group;
    return nullptr;
}

bool supported(const Config& c) {
    const auto* const rate = native_rate(c.sample_rate);
    if (!rate || c.slots != kStandardSlotCount || c.slot_mask > kStereoSlotMask ||
        c.msb_right != MsbRight::automatic || !(c.tuning == Tuning{}))
        return false;
    if (c.mode == Mode::internal)
        return rate->codec && c.sample_bits == SampleWidth::bits16 && c.role == Role::controller;
    // MCLK is not supported yet: its divider and its pad, GPIO28, are unverified.
    return c.mode == Mode::standard && c.framing != Framing::pcm_short &&
           c.slot_bits != SampleWidth::bits24 && !c.mclk.valid() && pad_group(c) != nullptr;
}

/** @brief Bytes per slot in the DMA buffer. A stereo pair of 16-bit samples is one 32-bit word with
 * the left one in the low half, in the codec's FIFO and in the I2S FIFO's 16R16L mode; 32-bit slots
 * take one word each, left first. */
std::uint32_t slot_bytes(const Config& c) {
    return c.mode == Mode::standard && c.slot_bits == SampleWidth::bits32 ? 4U : 2U;
}

/** @brief The analog DAC has only a left channel (sys_hal_aud_dacr_en() in
 * ap/middleware/soc/bk7258_ap/hal/sys_hal.c), so its buffer holds mono. */
std::uint32_t wire_frame_bytes(const Config& c, const bool transmit) {
    return slot_bytes(c) * (transmit && c.mode == Mode::internal ? 1U : 2U);
}

/** @brief How far a sample moves down in its slot. The SDK's word is always as wide as the slot, so
 * right-justified framing has to place a narrower sample here. */
int right_shift(const Config& c) {
    return c.mode == Mode::standard && c.framing == Framing::right_justified
               ? sample_width_bits(c.slot_bits) - sample_width_bits(c.sample_bits)
               : 0;
}

/** @brief Loads a sample left-aligned in 32 bits. */
std::int32_t load(const std::uint8_t* const data, const std::size_t size) {
    std::uint32_t value{};
    std::memcpy(&value, data, size);
    return static_cast<std::int32_t>(size == 2U ? value << 16U : value);
}

/** @brief Stores the upper bytes of a left-aligned sample. */
void store(std::uint8_t* const data, const std::int32_t sample, const std::size_t size) {
    const auto value = static_cast<std::uint32_t>(sample) >> (size == 2U ? 16U : 0U);
    std::memcpy(data, &value, size);
}

/** @brief Converts frames to the DMA layout; an unselected slot is silent. A right-justified sample
 * is sign-extended. */
void encode(
    const Config& c, const std::uint8_t* data, std::uint8_t* wire, const std::uint32_t frames) {
    const auto sample = sample_storage_bytes(c.sample_bits);
    const auto slot = slot_bytes(c);
    const auto shift = right_shift(c);
    const bool stereo = c.slot_mask == kStereoSlotMask;
    for (std::uint32_t n = 0; n < frames; ++n) {
        auto left = load(data, sample);
        data += sample;
        auto right = left;
        if (stereo) {
            right = load(data, sample);
            data += sample;
        }
        if (c.mode == Mode::internal) {
            store(wire, left / 2 + right / 2, slot);
            wire += slot;
            continue;
        }
        store(wire, c.slot_mask & kLeftSlotMask ? left >> shift : 0, slot);
        store(wire + slot, c.slot_mask & kRightSlotMask ? right >> shift : 0, slot);
        wire += 2U * slot;
    }
}

/** @brief Converts captured frames from the DMA layout and drops an unselected slot. */
void decode(
    const Config& c, const std::uint8_t* wire, std::uint8_t* data, const std::uint32_t frames) {
    const auto sample = sample_storage_bytes(c.sample_bits);
    const auto slot = slot_bytes(c);
    const auto shift = right_shift(c);
    for (std::uint32_t n = 0; n < frames; ++n, wire += 2U * slot)
        for (std::uint32_t side = 0; side < 2U; ++side)
            if (c.slot_mask & (1U << side)) {
                const auto value = static_cast<std::uint32_t>(load(wire + side * slot, slot));
                store(data, static_cast<std::int32_t>(value << shift), sample);
                data += sample;
            }
}

/** @brief Accounts for the page the DMA has left. */
void complete_page(Stream& s, const std::uint32_t frame) {
    if (s.transmit) {
        const auto played = std::min(s.queued, s.page_bytes);
        if (played != 0U)
            std::memset(s.buffer + s.page * s.page_bytes, 0, s.page_bytes);
        s.silence = played != 0U ? 0U : std::min(kDrainBytes, s.silence + s.page_bytes);
        s.queued -= played;
        if (played < s.page_bytes)
            ++s.losses;
    } else {
        s.queued += s.page_bytes;
        s.frames += s.page_bytes / frame;
        if (s.queued > s.bytes - s.page_bytes) { // The DMA writes the oldest page next.
            s.queued -= s.page_bytes;
            ++s.losses;
        }
    }
    s.page = (s.page + 1U) % kPages;
}

/** @brief DMA interrupt after each page. Its address tells the pages passed, so a late interrupt
 * catches up. Runs on either core, also just after the other one closed the stream. */
void page_done(const dma_id_t channel) {
    const SpinlockGuard guard(stream_lock);
    for (auto& owner : owners)
        for (auto* const s : {&owner.tx, &owner.rx}) {
            if (!s->active || s->channel != channel)
                continue;
            const auto address =
                s->transmit ? dma_get_src_read_addr(channel) : dma_get_dest_write_addr(channel);
            const auto offset = address - reinterpret_cast<std::uintptr_t>(s->buffer);
            const auto now = offset / s->page_bytes % kPages; // The end is the start again.
            while (s->page != now)
                complete_page(*s, wire_frame_bytes(owner.config, s->transmit));
        }
}

/** @brief Allocates the buffer and sets up its repeating DMA channel, without starting it. */
Result prepare(Stream& s, const Config& c, const bool transmit, const dma_dev_t device,
    const std::uint32_t fifo) {
    const auto page_frames = (c.dma_frames + kPageFrameStep - 1U) / kPageFrameStep * kPageFrameStep;
    s = {};
    s.transmit = transmit;
    s.page_bytes = page_frames * wire_frame_bytes(c, transmit);
    s.bytes = s.page_bytes * kPages;
    s.silence = kDrainBytes;
    s.buffer = static_cast<std::uint8_t*>(os_zalloc(s.bytes)); // Always internal RAM.
    if (!s.buffer)
        return Result::no_memory;
    s.user = device;
    s.channel = bk_dma_alloc(s.user);
    if (s.channel >= DMA_ID_MAX)
        return Result::busy;
    const auto start = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(s.buffer));
    dma_port_config_t memory{};
    memory.dev = DMA_DEV_DTCM;
    memory.width = DMA_DATA_WIDTH_32BITS;
    memory.addr_inc_en = DMA_ADDR_INC_ENABLE;
    memory.addr_loop_en = DMA_ADDR_LOOP_ENABLE;
    memory.start_addr = start;
    memory.end_addr = start + s.bytes;
    // As the SDK's audio streams set it up: a four-byte loop on the FIFO register.
    auto port = memory;
    port.dev = device;
    port.width =
        transmit && c.mode == Mode::internal ? DMA_DATA_WIDTH_16BITS : DMA_DATA_WIDTH_32BITS;
    port.start_addr = fifo;
    port.end_addr = fifo + 4U;
    dma_config_t config{};
    config.mode = DMA_WORK_MODE_REPEAT;
    config.chan_prio = 1;
    config.src = transmit ? memory : port;
    config.dst = transmit ? port : memory;
    if (bk_dma_init(s.channel, &config) != BK_OK ||
        bk_dma_set_transfer_len(s.channel, s.page_bytes) != BK_OK ||
        bk_dma_register_isr(s.channel, nullptr, page_done) != BK_OK ||
        bk_dma_enable_finish_interrupt(s.channel) != BK_OK)
        return Result::failed;
#if CONFIG_SPE
    (void)bk_dma_set_src_sec_attr(s.channel, DMA_ATTR_SEC);
    (void)bk_dma_set_dest_sec_attr(s.channel, DMA_ATTR_SEC);
#endif
    const SpinlockGuard guard(stream_lock);
    s.active = true;
    return Result::success;
}

/** @brief Stops the DMA and frees its channel and buffer; nothing touches them afterwards. */
void finish(Stream& s) {
    {
        const SpinlockGuard guard(stream_lock);
        s.active = false;
    }
    if (s.channel < DMA_ID_MAX) {
        (void)bk_dma_stop(s.channel);
        (void)bk_dma_disable_finish_interrupt(s.channel);
        (void)bk_dma_deinit(s.channel);
        (void)bk_dma_free(s.user, s.channel);
    }
    if (s.buffer)
        os_free(s.buffer);
    s = {};
}

/** @brief Opens the DAC as the SDK's speaker stream does: muted until its DMA runs on silence. */
Result open_dac(const Config& c, Stream& s) {
    aud_dac_config_t dac{};
    dac.dac_chl = AUD_DAC_CHL_L;
    dac.samp_rate = c.sample_rate;
    dac.work_mode = AUD_DAC_WORK_MODE_DIFFEN;
    dac.dac_gain = kDigitalGain;
    dac.dac_clk_invert = AUD_DAC_CLK_INVERT_RISING;
    dac.clk_src = AUD_CLK_XTAL;
    std::uint32_t fifo{};
    if (bk_aud_dac_init(&dac) != BK_OK || bk_aud_set_ana_dac_gain(kDacAnalogGain) != BK_OK ||
        bk_aud_dac_get_fifo_addr(&fifo) != BK_OK)
        return Result::failed;
    const auto result = prepare(s, c, true, DMA_DEV_AUDIO, fifo);
    if (result != Result::success)
        return result;
    if (bk_dma_start(s.channel) != BK_OK || bk_aud_dac_mute() != BK_OK ||
        bk_aud_dac_start() != BK_OK)
        return Result::failed;
    rtos_delay_milliseconds(kDacSettleMs);
    return bk_aud_dac_unmute() == BK_OK ? Result::success : Result::failed;
}

/** @brief Opens both microphone inputs; mic 1 is the left slot and mic 2 the right one. */
Result open_adc(const Config& c, Stream& s) {
    aud_adc_config_t adc{};
    adc.adc_chl = AUD_ADC_CHL_LR;
    adc.samp_rate = c.sample_rate;
    adc.adc_gain = kDigitalGain;
    adc.adc_samp_edge = AUD_ADC_SAMP_EDGE_RISING;
    adc.adc_mode = AUD_ADC_MODE_DIFFEN;
    adc.clk_src = AUD_CLK_XTAL;
    std::uint32_t fifo{};
    if (bk_aud_adc_init(&adc) != BK_OK || bk_aud_adc_get_fifo_addr(&fifo) != BK_OK)
        return Result::failed;
    const auto result = prepare(s, c, false, DMA_DEV_AUDIO_RX, fifo);
    if (result != Result::success)
        return result;
    return bk_dma_start(s.channel) == BK_OK && bk_aud_adc_start() == BK_OK ? Result::success
                                                                           : Result::failed;
}

/** @brief Closes the codec. The SDK's deinit functions return at once for a part that is not open,
 * and the last one takes the audio domain down, which deep sleep requires. */
void close_codec(Owner& owner) {
    if (owner.config.internal_tx) {
        (void)bk_aud_dac_mute();
        finish(owner.tx);
        (void)bk_aud_dac_deinit();
    }
    if (owner.config.internal_rx) {
        finish(owner.rx);
        (void)bk_aud_adc_deinit();
    }
}

bool release_pads(const Config& c) {
    bool clean = true;
    for (const auto pin : {c.bclk, c.ws, c.din, c.dout})
        clean = release_pin(number(pin)) && clean;
    return clean;
}

/** @brief Closes I2S; only a pad can stay behind, and then another call is safe. */
bool close_i2s(Owner& owner) {
    finish(owner.tx);
    finish(owner.rx);
    if (owner.driver) { // bk_i2s_stop() reads the block that bk_i2s_deinit() frees.
        (void)bk_i2s_stop();
        (void)bk_i2s_deinit();
        (void)bk_i2s_driver_deinit();
        owner.driver = false;
    }
    return release_pads(owner.config);
}

/** @brief Releases everything. After a failure the port stays taken, so close() can try again. */
bool release(Owner& owner) {
    bool clean = true;
    if (owner.config.mode == Mode::internal)
        close_codec(owner);
    else
        clean = close_i2s(owner);
    owner.active = !clean;
    return clean;
}

/** @brief Opens I2S on the first of its three data channels, which the pads carry. */
Result open_i2s(Owner& owner) {
    const auto& c = owner.config;
    const auto& group = kPadGroups[owner.group];
    const auto pin = [&](const PinId id, const std::size_t function) {
        return map_pin(number(id), group.functions[function]);
    };
    if (!pin(c.bclk, 0) || !pin(c.ws, 1) || !pin(c.din, 2) || !pin(c.dout, 3))
        return Result::failed;
    i2s_config_t config = DEFAULT_I2S_CONFIG();
    config.role = c.role == Role::controller ? I2S_ROLE_MASTER : I2S_ROLE_SLAVE;
    config.work_mode = c.framing == Framing::philips          ? I2S_WORK_MODE_I2S
                       : c.framing == Framing::left_justified ? I2S_WORK_MODE_LEFTJUST
                                                              : I2S_WORK_MODE_RIGHTJUST;
    config.data_length = sample_width_bits(c.slot_bits);
    config.store_mode =
        c.slot_bits == SampleWidth::bits16 ? I2S_LRCOM_STORE_16R16L : I2S_LRCOM_STORE_LRLR;
    config.samp_rate = native_rate(c.sample_rate)->selector;
    (void)bk_i2s_driver_init();
    if (bk_i2s_init_without_gpio(static_cast<i2s_gpio_group_id_t>(owner.group), &config) != BK_OK) {
        // Out of memory. bk_i2s_deinit() would read the block that is missing.
        (void)bk_i2s_driver_deinit();
        return Result::no_memory;
    }
    owner.driver = true;
    std::uint32_t fifo{};
    auto result =
        bk_i2s_get_data_addr(I2S_CHANNEL_1, &fifo) == BK_OK ? Result::success : Result::failed;
    if (result == Result::success && c.dout.valid())
        result = prepare(owner.tx, c, true, group.tx, fifo);
    if (result == Result::success && c.din.valid())
        result = prepare(owner.rx, c, false, group.rx, fifo);
    // The order of the SDK's bk_i2s_start(), which knows only the channels it set up itself.
    if (result == Result::success &&
        (bk_i2s_enable(I2S_ENABLE) != BK_OK ||
            (c.dout.valid() && bk_dma_start(owner.tx.channel) != BK_OK) ||
            (c.din.valid() && bk_dma_start(owner.rx.channel) != BK_OK) || bk_i2s_start() != BK_OK))
        result = Result::failed;
    return result;
}

Owner* opened(const Port port) {
    return port < owners.size() && owners[port].active ? &owners[port] : nullptr;
}

} // namespace

Capabilities capabilities() {
    Capabilities c{};
    c.controllers = kPorts;
    c.modes = mode_mask(Mode::standard) | mode_mask(Mode::internal);
    c.tx = c.rx = c.duplex = true;
    return c;
}

Result open(const Config& c, Port& port) {
    if ((!transmits(c) && !receives(c)) || !c.dma_frames || c.dma_frames > kMaximumDmaFrames ||
        !c.slot_mask)
        return Result::invalid_argument;
    if (c.controller >= int(kPorts) || !supported(c))
        return Result::unsupported;
    const Port index = c.controller > 0 ? static_cast<Port>(c.controller) : Port{0};
    if (owners[index].active)
        return Result::busy;
    // There is one DAC and one ADC, and the SDK's I2S driver runs one I2S at a time.
    for (const auto& other : owners)
        if (other.active && other.config.mode == c.mode &&
            (c.mode == Mode::standard || (other.config.internal_tx && c.internal_tx) ||
                (other.config.internal_rx && c.internal_rx)))
            return Result::busy;
    auto& owner = owners[index];
    owner = {};
    owner.config = c;
    auto result = Result::success;
    if (c.mode == Mode::internal) {
        if (c.internal_tx)
            result = open_dac(c, owner.tx);
        if (result == Result::success && c.internal_rx)
            result = open_adc(c, owner.rx);
    } else {
        owner.group = static_cast<std::uint8_t>(pad_group(c) - kPadGroups.data());
        result = open_i2s(owner);
    }
    port = index;
    if (result == Result::success) {
        owner.active = true;
        return result;
    }
    if (!release(owner))
        return Result::failed;
    // `failed` would keep the pads reserved, and here all of them are released.
    return result == Result::failed ? Result::unsupported : result;
}

Result close(const Port port) {
    auto* const owner = opened(port);
    if (!owner)
        return Result::invalid_argument;
    return release(*owner) ? Result::success : Result::failed;
}

Transfer read(const Port port, std::uint8_t* const data, const std::size_t size) {
    auto* const owner = opened(port);
    if (!owner || !receives(owner->config) || (!data && size))
        return {Result::invalid_argument, 0};
    auto& s = owner->rx;
    const auto frame = frame_bytes(owner->config);
    const auto wire = wire_frame_bytes(owner->config, false);
    const auto frames = static_cast<std::uint32_t>(size / frame);
    std::uint32_t done{};
    while (done < frames) {
        const SpinlockGuard guard(stream_lock);
        const auto offset = (s.page * s.page_bytes + s.bytes - s.queued) % s.bytes;
        const auto count =
            std::min({frames - done, kLockedFrames, s.queued / wire, (s.bytes - offset) / wire});
        if (count == 0U)
            break;
        decode(owner->config, s.buffer + offset, data + done * frame, count);
        s.queued -= count * wire;
        done += count;
    }
    return {Result::success, done * frame};
}

Transfer write(const Port port, const std::uint8_t* const data, const std::size_t size) {
    auto* const owner = opened(port);
    if (!owner || !transmits(owner->config) || (!data && size))
        return {Result::invalid_argument, 0};
    auto& s = owner->tx;
    const auto frame = frame_bytes(owner->config);
    const auto wire = wire_frame_bytes(owner->config, true);
    const auto frames = static_cast<std::uint32_t>(size / frame);
    std::uint32_t done{};
    while (done < frames) {
        const SpinlockGuard guard(stream_lock);
        // The DMA reads the current page, so a stream that starts or ran dry goes on in the next.
        const auto queued = std::max(s.queued, s.page_bytes);
        const auto offset = (s.page * s.page_bytes + queued) % s.bytes;
        const auto count = std::min(
            {frames - done, kLockedFrames, (s.bytes - queued) / wire, (s.bytes - offset) / wire});
        if (count == 0U)
            break;
        encode(owner->config, data + done * frame, s.buffer + offset, count);
        s.queued = queued + count * wire;
        s.frames += count;
        done += count;
    }
    return {Result::success, done * frame};
}

bool tx_idle(const Port port) {
    const auto* const owner = opened(port);
    if (!owner)
        return false;
    const SpinlockGuard guard(stream_lock);
    return !owner->tx.active || (owner->tx.queued == 0U && owner->tx.silence >= kDrainBytes);
}

/** @brief The DMA plays whatever write() has accepted; nothing waits for more. */
Result flush_pending(const Port port) {
    const auto* const owner = opened(port);
    return owner && transmits(owner->config) ? Result::success : Result::invalid_argument;
}

Status status(const Port port) {
    const auto* const owner = opened(port);
    if (!owner)
        return {};
    const auto frame = static_cast<std::uint32_t>(frame_bytes(owner->config));
    const SpinlockGuard guard(stream_lock);
    return {owner->rx.frames * frame, owner->tx.frames * frame, owner->rx.losses, owner->tx.losses,
        owner->config.sample_rate};
}

} // namespace newmota::platform::i2s
