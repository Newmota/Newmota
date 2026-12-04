/*
  der_writer.h - bounded DER encoder

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace newmota::support {

/** @brief Writes DER from the end of a buffer, so lengths are known when they are written. */
class DerWriter {
  public:
    DerWriter(std::uint8_t* const output, const std::size_t capacity)
        : start_{output}, position_{output + capacity} {}

    [[nodiscard]] bool ok() const { return ok_; }

    [[nodiscard]] const std::uint8_t* data() const { return position_; }

    [[nodiscard]] std::size_t mark() const { return static_cast<std::size_t>(position_ - start_); }

    void bytes(const std::uint8_t* const data, const std::size_t size) {
        if (!ok_ || static_cast<std::size_t>(position_ - start_) < size) {
            ok_ = false;
            return;
        }
        position_ -= size;
        if (size != 0U)
            std::memcpy(position_, data, size);
    }

    void byte(const std::uint8_t value) { bytes(&value, 1); }

    /** @brief Closes an element whose content was written since mark. */
    void wrap(const std::uint8_t tag, const std::size_t mark) {
        const std::size_t length = mark - this->mark();
        if (length < 0x80U) {
            byte(static_cast<std::uint8_t>(length));
        } else if (length < 0x100U) {
            byte(static_cast<std::uint8_t>(length));
            byte(0x81);
        } else {
            byte(static_cast<std::uint8_t>(length));
            byte(static_cast<std::uint8_t>(length >> 8U));
            byte(0x82);
        }
        byte(tag);
    }

    void element(const std::uint8_t tag, const std::uint8_t* const data, const std::size_t size) {
        const std::size_t end = mark();
        bytes(data, size);
        wrap(tag, end);
    }

  private:
    std::uint8_t* start_;
    std::uint8_t* position_;
    bool ok_{true};
};

} // namespace newmota::support
