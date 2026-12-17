/*
  help.h - the Help command's reply for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file help.h
 * @brief Writes Help's command list page by page, without storage.
 */

#pragma once

#include "core/command/command.h"
#include "support/text.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace newmota {

/**
 * @brief Writes `{"Help":["Name",...]}` one name at a time, with `"Next":<n>` when page n holds
 * the names that follow.
 *
 * Every page is laid out again from the first name: a page ends before the name that would take
 * the reply past kPageBytes, so the breaks depend only on the names and the prefix. A page stays
 * at half of kMaximumCommandResponseLength, so a command chain such as "Help; Power" still fits the
 * MQTT result mirror, which holds all its replies in one buffer of that size.
 */
class HelpWriter final {
  public:
    /** @brief Starts page @p page of the names that begin with @p prefix, in any case. */
    HelpWriter(CommandOutput& output, const std::string_view prefix, const std::uint16_t page)
        : output_(output), prefix_(prefix), page_(page) {
        (void)output_.write("{\"Help\":[");
    }

    /** @brief Adds every name of a packed table, as NEWMOTA_COMMAND_TABLE() declares one. */
    void add_table(const char* names) {
        for (std::size_t size; (size = std::strlen(names)) != 0U; names += size + 1U)
            add({names, size});
    }

    /** @brief Adds @p name when it begins with the prefix and falls on the requested page. */
    void add(const std::string_view name) {
        if (next_ || name.size() < prefix_.size() ||
            !support::ascii_iequals({name.data(), prefix_.size()}, prefix_))
            return;
        const std::size_t size = name.size() + 3U; // quotes and comma
        if (used_ + size > kPageLimit) {
            if (current_ == page_) {
                next_ = true;
                return;
            }
            ++current_;
            used_ = kHead;
            first_ = true;
        }
        used_ += size;
        if (current_ != page_)
            return;
        (void)output_.format(
            first_ ? "\"%.*s\"" : ",\"%.*s\"", static_cast<int>(name.size()), name.data());
        first_ = false;
    }

    /** @brief Closes the list; @return handled, or failed when the output failed. */
    [[nodiscard]] CommandStatus finish() {
        const bool written = next_ ? output_.format("],\"Next\":%u}", unsigned(page_) + 1U)
                                   : output_.write("]}");
        return written && !output_.failed() ? CommandStatus::handled : CommandStatus::failed;
    }

  private:
    static constexpr std::size_t kPageBytes = 512U; ///< One whole reply, the closing text included.
    static constexpr std::size_t kHead = sizeof("{\"Help\":[") - 1U;
    static constexpr std::size_t kPageLimit = kPageBytes - (sizeof("],\"Next\":65536}") - 1U);

    CommandOutput& output_;
    std::string_view prefix_;
    std::uint16_t page_;
    std::uint16_t current_{1U};
    std::size_t used_{kHead};
    bool first_{true};
    bool next_{false};
};

} // namespace newmota
