/*
  record_file.h - The file format of every stored record of Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file record_file.h
 * @brief One checksummed record in /.newmota, in one file or in two files A and B.
 *
 * Every owner of stored data (the settings, a driver, a service) describes its record with a
 * RecordSpec and keeps one RecordFile. The owner supplies the buffer: kRecordHeaderSize bytes for
 * the header, then its payload, so a record is never copied.
 *
 * The header names the owner, the version of the payload and the class of the record. The class
 * alone decides whether a backup takes a record; a restore asks the OwnedRecord of that name.
 *
 * A save replaces a file with one filesystem::write_file. LittleFS commits a file on sync, so a
 * power cut leaves the old or the new content. A file of at most 512 bytes even lies in the block
 * of its folder, whose commits carry a checksum of their own: such a record has one file. A
 * larger one, and the settings, use two: a save writes the file that was not loaded, and a load
 * takes the newest intact one. The generation in the header orders them, also across its wrap.
 *
 * LittleFS commits the entry of a new file before its data, so a file of 0 bytes counts as
 * missing. A damaged file never stops a save, it gets replaced. Saves stay closed only while a
 * file cannot be read or holds an intact record of newer firmware.
 */
#pragma once
#include "newmota_features.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace newmota {

/** @brief What a stored value belongs to; it decides what a backup or a reset does with it. */
enum class RecordClass : std::uint8_t {
    config = 1, ///< Set by the user.
    board = 2,  ///< Belongs to this board: calibration, addresses.
    values = 3, ///< Counted or measured, as an energy total.
    local = 4,  ///< Only means something on this device, as the boot count.
};

/** @brief The first bytes of every record, little endian as every supported chip. */
struct RecordHeader final {
    std::array<char, 4> magic{}; ///< Names the owner.
    std::uint8_t version{};      ///< Of the payload.
    RecordClass record_class{};
    std::uint16_t size{};       ///< Of the payload.
    std::uint32_t generation{}; ///< Counts the saves; never 0 in a file.
    std::uint32_t crc{};        ///< CRC-32 of the fields above and the payload.
};

inline constexpr std::size_t kRecordHeaderSize = 16;
static_assert(sizeof(RecordHeader) == kRecordHeaderSize);

/**
 * @brief Checks the length and checksum of a whole record of any owner.
 * @param header Set when the record is intact.
 */
[[nodiscard]] bool intact_record(
    const std::uint8_t* record, std::size_t size, RecordHeader& header);

/** @brief Writes the low @p bytes bytes of @p value, little endian. */
void put_le(std::uint8_t* target, std::uint32_t value, std::size_t bytes);
/** @brief Reads what put_le() wrote. */
[[nodiscard]] std::uint32_t get_le(const std::uint8_t* source, std::size_t bytes);

/**
 * @brief Whether generation @p candidate was written after @p reference.
 *
 * Serial-number order (RFC 1982) keeps two adjacent generations ordered across the wrap.
 */
[[nodiscard]] constexpr bool newer_generation(
    const std::uint32_t candidate, const std::uint32_t reference) {
    return candidate != reference &&
           static_cast<std::uint32_t>(candidate - reference) < 0x80000000U;
}

/** @brief The generation a save writes after @p generation; it skips 0 when it wraps. */
[[nodiscard]] constexpr std::uint32_t next_generation(const std::uint32_t generation) {
    return generation == UINT32_MAX ? 1U : generation + 1U;
}

/** @brief Refuses every save while @p locked, so that no save replaces restored records. */
#if USE_WEB_BACKUP
void lock_records(bool locked);
[[nodiscard]] bool records_locked();
#else
[[nodiscard]] constexpr bool records_locked() {
    return false;
}
#endif

/** @brief Name, format and content check of one owner's record. */
struct RecordSpec final {
    /** @brief The file. A name that ends in ".a" is a pair with a second file ".b". */
    const char* path;
    std::array<char, 4> magic;
    /** @brief A stored record with a lower version is replaced, one with a higher is kept. */
    std::uint8_t version;
    RecordClass record_class;
    /** @brief The only accepted payload size, or 0 when it varies. */
    std::uint16_t payload_size{};
    /**
     * @brief Checks the content of an intact payload, or decodes it into @p context.
     *
     * A restore only checks and gives no context.
     */
    bool (*valid)(const std::uint8_t* payload, std::size_t size, void* context){};
    /** @brief Whether a refused payload comes from newer firmware rather than from damage. */
    bool refused_is_newer{};
    /** @brief Removes from the payload of a backup what was only true on that day. */
    void (*restoring)(std::uint8_t* payload){};
};

/**
 * @brief Fills in the header of the record whose payload follows it in @p record.
 * @return Its checksum.
 */
std::uint32_t seal_record(const RecordSpec& spec, std::uint32_t generation, std::uint8_t* record,
    std::size_t payload_size);

/** @brief The outcome of RecordFile::load(). */
enum class RecordState : std::uint8_t {
    unavailable, /**< No file system, or a file could not be read. */
    absent,      /**< Nothing is stored. */
    damaged,     /**< No stored record is usable. */
    newer,       /**< Only a record of newer firmware is stored. */
    recovered,   /**< A record was loaded, but the other file is not usable. */
    loaded,
};

/** @brief A buffer for a record with a payload of @p kPayloadSize bytes. */
template <std::size_t kPayloadSize> struct RecordBuffer final {
    static_assert(kRecordHeaderSize + kPayloadSize <= 512U, "larger records need two files");
    alignas(std::uint32_t) std::array<std::uint8_t, kRecordHeaderSize + kPayloadSize> record{};

    [[nodiscard]] std::uint8_t* payload() { return record.data() + kRecordHeaderSize; }
};

/** @brief A record in memory of its own. */
struct LoadedRecord final {
    RecordState state{RecordState::unavailable};
    std::unique_ptr<std::uint8_t[]> record;
    std::size_t size{}; ///< Of the payload.

    /** @brief The payload, or nullptr when none was loaded. */
    [[nodiscard]] const std::uint8_t* payload() const {
        return state >= RecordState::recovered ? record.get() + kRecordHeaderSize : nullptr;
    }
};

/** @brief The stored record of one owner. */
class RecordFile {
  public:
    constexpr explicit RecordFile(const RecordSpec& spec) : spec_(spec) {}

    /**
     * @brief Reads the newest usable record into @p record; never writes.
     * @param record At least the header size; its content is only defined after a loaded record.
     * @param context Passed to RecordSpec::valid.
     * @param size Set to the size of the loaded payload.
     */
    RecordState load(std::uint8_t* record, std::size_t capacity, void* context = nullptr,
        std::size_t* size = nullptr);

    /** @brief Loads a payload of any size; unavailable, with closed saves, without memory for it.
     */
    [[nodiscard]] LoadedRecord load(void* context = nullptr);

    /** @brief Loads a payload of fixed size; false when none was loaded. */
    template <std::size_t kSize> [[nodiscard]] bool load(RecordBuffer<kSize>& buffer) {
        return load(buffer.record.data(), buffer.record.size()) >= RecordState::recovered;
    }

    /**
     * @brief Stores the payload in @p record, whose header it fills in.
     *
     * Nothing is written when the stored record already has this payload.
     * @return false when saves are closed or the write failed; the stored record is unchanged then.
     */
    [[nodiscard]] bool save(std::uint8_t* record, std::size_t payload_size);

    template <std::size_t kSize> [[nodiscard]] bool save(RecordBuffer<kSize>& buffer) {
        return save(buffer.record.data(), kSize);
    }

    /** @brief As save(), but also over a record that load() keeps. */
    [[nodiscard]] bool replace(std::uint8_t* record, std::size_t payload_size);

    /** @brief Removes the file with the content before the last save. */
    [[nodiscard]] bool remove_other();

    /** @brief Removes the record. */
    [[nodiscard]] bool remove();

    /** @brief Whether the last load() allows saves. */
    [[nodiscard]] bool writable() const { return writable_; }

    /** @brief The file of the loaded record: 0, or 1 for ".b". */
    [[nodiscard]] std::uint8_t slot() const { return slot_; }

    /** @brief The number of the last save, or 0 when no record was loaded or saved. */
    [[nodiscard]] std::uint32_t generation() const { return loaded_ ? generation_ : 0U; }

  protected:
    const RecordSpec& spec_;
    std::uint32_t generation_{}; ///< Of the newest intact record, loaded or not.
    std::uint32_t crc_{};
    std::uint8_t slot_{1U}; ///< The file of the loaded record; a save writes the other one.
    bool loaded_{};
    bool writable_{};
};

/** @brief The outcome of the restore of one record. */
enum class RestoreResult : std::uint8_t {
    accepted,
    skipped,        /**< Intact, but this firmware has no owner for it or uses another format. */
    invalid,        /**< Damaged, or not the record that its name tells. */
    other_chip,     /**< Its pins belong to another chip. */
    invalid_wiring, /**< A pin function that this firmware cannot use. */
    no_memory,
    failed, /**< The file could not be read, or the record could not be written. */
};

#if USE_WEB_BACKUP
/** @brief Whether @p name can be that of a record: a few small letters, digits and hyphens. */
[[nodiscard]] bool is_record_name(std::string_view name);

/** @brief The name of the record in the file @p path, without ".a" or ".b"; empty for others. */
[[nodiscard]] std::string_view record_name(std::string_view path);

/**
 * @brief The record of a driver or service that a backup and a restore find by its name.
 *
 * Every such record is a global object, whose constructor adds it to the list. So a restore knows
 * the records of this firmware, also those whose owner has not loaded anything yet.
 */
class OwnedRecord final : public RecordFile {
  public:
    explicit OwnedRecord(const RecordSpec& spec);

    [[nodiscard]] static const OwnedRecord* first() { return first_; }

    [[nodiscard]] const OwnedRecord* next() const { return next_; }

    [[nodiscard]] const RecordSpec& spec() const { return spec_; }

    /** @brief The record with @p name, or nullptr when no owner in this firmware uses it. */
    [[nodiscard]] static OwnedRecord* find(std::string_view name);

    /**
     * @brief Checks a record of a backup and, with @p write, stores it past the lock.
     *
     * It gets the next generation of this device. Its owner still has the values from before, so
     * its saves stay closed until it loads the record at the next start.
     * @param path The file that holds the record.
     */
    [[nodiscard]] static RestoreResult restore(
        std::string_view name, std::string_view path, bool write);

  private:
    static OwnedRecord* first_;
    OwnedRecord* next_;
};
#else
using OwnedRecord = RecordFile;
#endif

} // namespace newmota
