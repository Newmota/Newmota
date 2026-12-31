/*
  record_file.cpp - The file format of every stored record of Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file record_file.cpp
 * @brief Choice of the newest intact record and its replacement with one write.
 */
#include "core/storage/record_file.h"

#include "core/storage/filesystem.h"
#include "support/crc32.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <new>
#include <utility>

namespace newmota {
namespace {
constexpr std::size_t kCrcOffset = offsetof(RecordHeader, crc);
constexpr std::size_t kLargestRecord = kRecordHeaderSize + UINT16_MAX;

#if USE_WEB_BACKUP
bool locked{};
#endif

std::uint32_t checksum(const std::uint8_t* const record, const std::size_t payload_size) {
    auto crc = support::crc32_update(support::kCrc32InitialState, record, kCrcOffset);
    crc = support::crc32_update(crc, record + kRecordHeaderSize, payload_size);
    return support::crc32_finalize(crc);
}

/** @brief The path of file 0 or 1; a record with one file has only the first. */
class Path final {
  public:
    Path(const RecordSpec& spec, const std::uint8_t slot) {
        const auto size = std::strlen(spec.path);
        if (size >= text_.size())
            return;
        std::memcpy(text_.data(), spec.path, size);
        if (slot != 0U)
            text_[size - 1U] = 'b';
    }

    [[nodiscard]] const char* get() const { return text_.data(); }

  private:
    std::array<char, 48> text_{};
};

[[nodiscard]] std::uint8_t file_count(const RecordSpec& spec) {
    const auto size = std::strlen(spec.path);
    return size > 2U && std::memcmp(spec.path + size - 2U, ".a", 2U) == 0 ? 2U : 1U;
}

/** @brief One file as load() found it. */
struct Slot final {
    RecordState state{RecordState::absent}; ///< loaded means usable.
    std::uint32_t generation{};
    std::uint32_t crc{};
    std::uint16_t size{};
};

Slot read_slot(const RecordSpec& spec, const std::uint8_t index, std::uint8_t* const record,
    const std::size_t capacity) {
    Slot slot;
    std::size_t size{};
    RecordHeader header;
    switch (filesystem::read_file(Path{spec, index}.get(), record, capacity, size)) {
    case filesystem::ReadResult::succeeded:
        break;
    case filesystem::ReadResult::not_found:
        return slot;
    case filesystem::ReadResult::too_large:
        // No record of this firmware is as large; one that says so is from newer firmware.
        std::memcpy(static_cast<void*>(&header), record, sizeof(header));
        slot.state = header.magic == spec.magic && header.size > capacity - kRecordHeaderSize
                         ? RecordState::newer
                         : RecordState::damaged;
        return slot;
    default:
        slot.state = RecordState::unavailable;
        return slot;
    }
    if (size == 0U)
        return slot;
    slot.state = RecordState::damaged;
    if (!intact_record(record, size, header) || header.magic != spec.magic)
        return slot;
    slot.generation = header.generation;
    slot.crc = header.crc;
    slot.size = header.size;
    if (header.version > spec.version)
        slot.state = RecordState::newer;
    else if (header.version == spec.version &&
             (spec.payload_size == 0U || header.size == spec.payload_size))
        slot.state = RecordState::loaded;
    return slot;
}
} // namespace

#if USE_WEB_BACKUP
void lock_records(const bool value) {
    locked = value;
}

bool records_locked() {
    return locked;
}
#endif

void put_le(std::uint8_t* target, std::uint32_t value, std::size_t bytes) {
    for (; bytes != 0U; --bytes, value >>= 8U)
        *target++ = static_cast<std::uint8_t>(value);
}

std::uint32_t get_le(const std::uint8_t* const source, std::size_t bytes) {
    std::uint32_t value{};
    while (bytes != 0U)
        value = value << 8U | source[--bytes];
    return value;
}

bool intact_record(const std::uint8_t* const record, const std::size_t size, RecordHeader& header) {
    if (size < kRecordHeaderSize)
        return false;
    RecordHeader stored;
    std::memcpy(static_cast<void*>(&stored), record, sizeof(stored));
    if (stored.size != size - kRecordHeaderSize || stored.crc != checksum(record, stored.size))
        return false;
    header = stored;
    return true;
}

std::uint32_t seal_record(const RecordSpec& spec, const std::uint32_t generation,
    std::uint8_t* const record, const std::size_t payload_size) {
    const RecordHeader header{spec.magic, spec.version, spec.record_class,
        static_cast<std::uint16_t>(payload_size), generation, 0U};
    std::memcpy(record, &header, sizeof(header));
    const auto crc = checksum(record, payload_size);
    std::memcpy(record + kCrcOffset, &crc, sizeof(crc));
    return crc;
}

RecordState RecordFile::load(std::uint8_t* const record, const std::size_t capacity,
    void* const context, std::size_t* const size) {
    generation_ = 0U;
    slot_ = 1U;
    loaded_ = false;
    std::array<Slot, 2> slots{};
    std::uint8_t held = 0U; // The file whose content is in the buffer.
    for (std::uint8_t index = 0U; index < file_count(spec_); ++index) {
        slots[index] = read_slot(spec_, index, record, capacity);
        if (slots[index].state != RecordState::absent)
            held = index;
        if (slots[index].generation != 0U &&
            (generation_ == 0U || newer_generation(slots[index].generation, generation_)))
            generation_ = slots[index].generation;
    }
    while (!loaded_) {
        const bool first = slots[0].state == RecordState::loaded;
        const bool second = slots[1].state == RecordState::loaded;
        if (!first && !second)
            break;
        const std::uint8_t newest =
            second && (!first || newer_generation(slots[1].generation, slots[0].generation)) ? 1U
                                                                                             : 0U;
        auto& slot = slots[newest];
        if (held != newest) {
            held = newest;
            slot = read_slot(spec_, newest, record, capacity);
            continue;
        }
        loaded_ =
            spec_.valid == nullptr || spec_.valid(record + kRecordHeaderSize, slot.size, context);
        if (loaded_) {
            slot_ = newest;
            crc_ = slot.crc;
            if (size != nullptr)
                *size = slot.size;
        } else {
            slot.state = spec_.refused_is_newer ? RecordState::newer : RecordState::damaged;
        }
    }
    const auto any = [&slots](const RecordState state) {
        return slots[0].state == state || slots[1].state == state;
    };
    writable_ = !any(RecordState::unavailable) && !any(RecordState::newer);
    if (loaded_)
        return writable_ && !any(RecordState::damaged) ? RecordState::loaded
                                                       : RecordState::recovered;
    for (const auto state : {RecordState::unavailable, RecordState::newer, RecordState::damaged}) {
        if (any(state))
            return state;
    }
    return RecordState::absent;
}

LoadedRecord RecordFile::load(void* const context) {
    LoadedRecord loaded;
    std::size_t capacity = kRecordHeaderSize;
    for (std::uint8_t index = 0U; index < file_count(spec_); ++index) {
        filesystem::EntryType type{};
        std::uint32_t size{};
        if (filesystem::stat(Path{spec_, index}.get(), type, size) ==
            filesystem::ReadResult::succeeded)
            capacity = std::max(capacity, std::min<std::size_t>(size, kLargestRecord));
    }
    loaded.record.reset(new (std::nothrow) std::uint8_t[capacity]);
    if (loaded.record)
        loaded.state = load(loaded.record.get(), capacity, context, &loaded.size);
    else
        writable_ = false;
    return loaded;
}

bool RecordFile::save(std::uint8_t* const record, const std::size_t payload_size) {
    if (!writable_ || records_locked() || payload_size > UINT16_MAX)
        return false;
    if (loaded_ && seal_record(spec_, generation_, record, payload_size) == crc_)
        return true;
    const auto generation = next_generation(generation_);
    const auto crc = seal_record(spec_, generation, record, payload_size);
    const std::uint8_t target = file_count(spec_) == 1U ? 0U : slot_ ^ 1U;
    if (filesystem::ensure_directory("/.newmota") != filesystem::MutationResult::succeeded ||
        filesystem::write_file(Path{spec_, target}.get(), record,
            kRecordHeaderSize + payload_size) != filesystem::MutationResult::succeeded)
        return false;
    generation_ = generation;
    crc_ = crc;
    slot_ = target;
    // What load() could not use would be reported as damaged at every start.
    if (!std::exchange(loaded_, true))
        (void)remove_other();
    return true;
}

bool RecordFile::replace(std::uint8_t* const record, const std::size_t payload_size) {
    const bool writable = std::exchange(writable_, true);
    const bool saved = save(record, payload_size);
    // The other file can be the one that closed the saves.
    writable_ = writable || (saved && remove_other());
    return saved;
}

bool RecordFile::remove_other() {
    return file_count(spec_) == 1U ||
           (!records_locked() &&
               filesystem::remove_if_exists(Path{spec_, std::uint8_t(slot_ ^ 1U)}.get()) ==
                   filesystem::MutationResult::succeeded);
}

bool RecordFile::remove() {
    if (records_locked())
        return false;
    // The older file goes first, so that a power cut never brings an older record back.
    for (std::uint8_t count = file_count(spec_); count != 0U; --count) {
        const std::uint8_t slot = file_count(spec_) == 1U ? 0U : slot_ ^ (count == 2U ? 1U : 0U);
        if (filesystem::remove_if_exists(Path{spec_, slot}.get()) !=
            filesystem::MutationResult::succeeded)
            return false;
    }
    generation_ = 0U;
    slot_ = 1U;
    loaded_ = false;
    writable_ = true;
    return true;
}

#if USE_WEB_BACKUP
bool is_record_name(const std::string_view name) {
    return !name.empty() && name.size() <= 24U &&
           std::all_of(name.begin(), name.end(), [](const char character) {
               return character == '-' || (character >= 'a' && character <= 'z') ||
                      (character >= '0' && character <= '9');
           });
}

std::string_view record_name(std::string_view path) {
    constexpr std::string_view folder{"/.newmota/"};
    if (path.substr(0U, folder.size()) != folder)
        return {};
    path.remove_prefix(folder.size());
    const auto end = path.substr(path.size() - std::min<std::size_t>(path.size(), 2U));
    if (end == ".a" || end == ".b")
        path.remove_suffix(2U);
    return is_record_name(path) ? path : std::string_view{};
}

OwnedRecord* OwnedRecord::first_{};

OwnedRecord::OwnedRecord(const RecordSpec& spec) : RecordFile(spec), next_(first_) {
    first_ = this;
}

OwnedRecord* OwnedRecord::find(const std::string_view name) {
    auto* owner = first_;
    while (owner != nullptr && record_name(owner->spec_.path) != name)
        owner = owner->next_;
    return owner;
}

RestoreResult OwnedRecord::restore(
    const std::string_view name, const std::string_view path, const bool write) {
    auto* const owner = find(name);
    if (write && owner != nullptr) {
        // The owner may not have done so, and the generation goes on. A repeated upload must not
        // open the saves again that the first one closed.
        const bool writable = owner->writable_;
        const bool read = owner->load().record != nullptr;
        owner->writable_ = owner->writable_ && writable;
        if (!read)
            return RestoreResult::no_memory;
    }
    filesystem::EntryType type{};
    std::uint32_t capacity{};
    if (filesystem::stat(path, type, capacity) != filesystem::ReadResult::succeeded)
        return RestoreResult::failed;
    if (capacity > kLargestRecord)
        return RestoreResult::invalid;
    const std::unique_ptr<std::uint8_t[]> record{new (std::nothrow) std::uint8_t[capacity]};
    if (!record)
        return RestoreResult::no_memory;
    std::size_t size{};
    RecordHeader header;
    if (filesystem::read_file(path, record.get(), capacity, size) !=
        filesystem::ReadResult::succeeded)
        return RestoreResult::failed;
    if (!intact_record(record.get(), size, header) || header.record_class == RecordClass::local)
        return RestoreResult::invalid;
    if (owner == nullptr)
        return RestoreResult::skipped;
    const auto& spec = owner->spec_;
    if (header.magic != spec.magic || header.record_class != spec.record_class)
        return RestoreResult::invalid;
    auto* const payload = record.get() + kRecordHeaderSize;
    if (header.version != spec.version ||
        (spec.payload_size != 0U && header.size != spec.payload_size) ||
        (spec.valid != nullptr && !spec.valid(payload, header.size, nullptr)))
        return RestoreResult::skipped;
    if (!write)
        return RestoreResult::accepted;
    if (spec.restoring != nullptr)
        spec.restoring(payload);
    locked = false;
    const bool saved = owner->replace(record.get(), header.size);
    locked = true;
    if (!saved)
        return RestoreResult::failed;
    owner->writable_ = false;
    return RestoreResult::accepted;
}
#endif

} // namespace newmota
