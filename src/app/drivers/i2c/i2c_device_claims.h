/*
  i2c_device_claims.h - Cooperative I2C slave-address ownership

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file i2c_device_claims.h
 * @brief Prevents cooperating protocol owners from binding the same physical slave.
 *
 * One bit per bus and seven-bit address, as Tasmota's I2cSetActive bitmap. Cooperative
 * application-task use only; claims do not block raw I2C transfers.
 */
#pragma once
#include <cstdint>

namespace newmota::i2c_devices {
/** @brief Marks one zero-based bus and seven-bit address as owned.
 * @return false for an unavailable bus, address 0 or above 0x7f, or an address already owned.
 */
[[nodiscard]] bool claim(std::uint8_t bus, std::uint8_t address);
/** @brief Clears one bus/address mark; clearing a free address does nothing. */
void release(std::uint8_t bus, std::uint8_t address);

class Lease;
/** @brief Claims @p address on @p bus into an empty lease; false leaves @p lease unchanged. */
[[nodiscard]] bool claim(std::uint8_t bus, std::uint8_t address, Lease& lease);
/** @brief Releases a held lease and empties it; an empty lease is left as it is. */
void release(Lease& lease);

/** @brief One bus/address claim held by a driver outside the I2C sensor frame.
 * Move-only, so exactly one owner can release it. It has no destructor, which keeps static
 * owners trivially destructible: owners release explicitly when their protocol work stops.
 */
class Lease final {
  public:
    constexpr Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    constexpr Lease(Lease&& other) noexcept : bus_{other.bus_}, address_{other.address_} {
        other.address_ = 0;
    }

    /** @brief Releases what this lease held, then takes over @p other's claim. */
    Lease& operator=(Lease&& other) noexcept {
        if (this != &other) {
            release(*this);
            bus_ = other.bus_;
            address_ = other.address_;
            other.address_ = 0;
        }
        return *this;
    }

    [[nodiscard]] constexpr bool held() const { return address_ != 0; }

  private:
    friend bool claim(std::uint8_t, std::uint8_t, Lease&);
    friend void release(Lease&);
    std::uint8_t bus_{}, address_{}; ///< Address 0 marks an empty lease.
};

static_assert(sizeof(Lease) == 2);
} // namespace newmota::i2c_devices
