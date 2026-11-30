/*
  i2c_device_claims.cpp - Cooperative I2C slave-address ownership

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file i2c_device_claims.cpp
 * @brief Keeps the per-bus 128-bit ownership bitmap for cooperating I2C drivers.
 */
#include "drivers/i2c/i2c_device_claims.h"
#include "newmota/platform/i2c.h"
#include <array>

namespace newmota::i2c_devices {
namespace {
using Bitmap = std::array<std::uint32_t, 4>; // 128 addresses
std::array<Bitmap, platform::i2c::kBusCount> claimed{};
} // namespace

bool claim(const std::uint8_t bus, const std::uint8_t address) {
    if (!address || address > 0x7f || bus >= claimed.size() || !platform::i2c::available(bus))
        return false;
    auto& word = claimed[bus][address >> 5];
    const auto bit = std::uint32_t{1} << (address & 31);
    if (word & bit)
        return false;
    word |= bit;
    return true;
}

void release(const std::uint8_t bus, const std::uint8_t address) {
    if (address <= 0x7f && bus < claimed.size())
        claimed[bus][address >> 5] &= ~(std::uint32_t{1} << (address & 31));
}

bool claim(const std::uint8_t bus, const std::uint8_t address, Lease& lease) {
    if (lease.held() || !claim(bus, address))
        return false;
    lease.bus_ = bus;
    lease.address_ = address;
    return true;
}

void release(Lease& lease) {
    if (lease.held())
        release(lease.bus_, lease.address_);
    lease.address_ = 0;
}
} // namespace newmota::i2c_devices
