/*
  command.h - command processing interfaces for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include "newmota_features.h"

#include <array>
#include <cstddef>
#include <cstdint>
#if !defined(NEWMOTA_IMAGE_SAFEBOOT)
#include <memory>
#endif
#include <string_view>

namespace newmota {

class Settings;
class RestartController;
class TimeService;
class PowerService;
class BootCounter;
class UrlUpdateService;
class WgetService;
class PingService;
#if USE_WIFI
class NetworkService;
#endif
#if USE_BERRY
class BerryService;
#endif

enum class CommandSource : std::uint8_t {
    serial,
    web_console,
    http,
    rule,
    timer,
    berry,
    internal,
#if USE_MQTT
    mqtt,
#endif
};

enum class CommandStatus : std::uint8_t {
    handled,
    invalid,
    failed,
    unknown,
};

enum class CommandState : std::uint8_t {
    invalid,
    off,
    on,
    toggle,
};

struct CommandRequest final {
    CommandSource source;
    std::string_view name;
    std::string_view payload;
    /** @brief The digits after the name; 1 when none were typed, as Tasmota's index. */
    std::uint16_t index;
    /** @brief Digits were typed, as Tasmota's usridx: only for commands that list all entries
     * without an index. A command without an indexed form ignores its digits. */
    bool has_index;
    bool has_payload;

    /**
     * @brief Determines whether this request asks for the current value.
     * @return true for a missing payload or a question-mark payload.
     */
    [[nodiscard]] bool is_query() const;
};

class CommandOutput final {
  public:
    using Writer = bool (*)(void* context, std::string_view text);

    /**
     * @brief Creates an output stream backed by a caller-provided writer.
     */
    constexpr CommandOutput(Writer writer, void* context) : writer_(writer), context_(context) {}

    /**
     * @brief Writes unmodified text to the response stream.
     * @return false after the first writer failure.
     */
    [[nodiscard]] bool write(std::string_view text);
    /**
     * @brief Formats and writes one bounded response fragment.
     * @return false on formatting overflow or writer failure.
     */
    [[nodiscard]] bool format(const char* format, ...);
    /**
     * @brief Writes @p text as an escaped JSON string.
     * @return false when output fails.
     */
    [[nodiscard]] bool json_string(std::string_view text);

    /**
     * @brief Reports whether any output operation has failed.
     */
    [[nodiscard]] bool failed() const { return failed_; }

    /**
     * @brief Returns the number of response bytes written successfully.
     */
    [[nodiscard]] std::size_t size() const { return size_; }

  private:
    Writer writer_;
    void* context_;
    std::size_t size_{0};
    bool failed_{false};
};

struct CommandResult final {
    CommandStatus status;
    bool response_suppressed;
    bool output_failed;
};

/** @brief Maximum number of commands accepted in one synchronous chain. */
inline constexpr std::size_t kMaximumCommandSegments = 16;

/** @brief Maximum canonical response payload retained by the MQTT result mirror. */
inline constexpr std::size_t kMaximumCommandResponseLength = 1024;

/**
 * @brief Maximum storage needed to decode one transport command segment.
 *
 * MQTT currently permits a 1280-byte frame and serial command lines are
 * smaller.  The command core keeps this limit independent of any transport.
 */
inline constexpr std::size_t kMaximumCommandSegmentLength = 1280;

using CommandSegmentVisitor = bool (*)(void*, std::string_view);

/**
 * @brief Validates one complete command line and its bounded chain structure.
 *
 * Semicolons delimit commands outside quoted strings and balanced JSON-like
 * objects/arrays. Empty segments are ignored. The optional count receives the
 * number of non-empty command segments.
 */
[[nodiscard]] bool validate_command_line(std::string_view line, std::size_t* count = nullptr);

/**
 * @brief Visits the raw, bounded command segments in one valid command line.
 *
 * Callers must validate the line first. Segment views remain valid only for
 * the duration of the callback and retain command-line escape bytes. A segment is a bounded
 * view into the line; no trailing zero follows it.
 */
[[nodiscard]] bool for_each_command_segment(
    std::string_view line, CommandSegmentVisitor visitor, void* context);

/**
 * @brief Decodes command-line escapes in one segment into caller storage.
 *
 * Outside quoted strings, `\\;` becomes `;` and `\\\\` becomes `\\`. Other
 * backslash sequences and all quoted-string contents are preserved.
 */
[[nodiscard]] bool decode_command_segment(
    std::string_view segment, char* output, std::size_t capacity, std::size_t& size);

/**
 * @brief Command lines that may start while another line runs.
 *
 * Berry starts one from inside a command: `Br newmota.cmd(...)`, a Berry command that issues
 * commands, or a Matter command whose Berry handler queries state. Each nested line needs its
 * own processor frames on the task stack, so one level is allowed and a deeper line is refused
 * with kCommandNestingResponse.
 */
inline constexpr std::uint8_t kMaximumCommandNesting = 1U;

/** @brief Response for a command line refused because too many lines already run. */
inline constexpr std::string_view kCommandNestingResponse = "{\"Command\":\"Nested too deeply\"}";

/** @brief Response for a command line that could not get its working memory. */
inline constexpr std::string_view kCommandNoMemoryResponse = "{\"Command\":\"Out of memory\"}";

/**
 * @brief Storage for the escaped segments of one command line.
 *
 * A segment without command-line escapes outside quotes is used in place. prepare() acquires
 * one buffer for the largest escaped segment before the first segment runs: the application
 * allocates it for this object's lifetime, Safeboot keeps a fixed buffer.
 */
class CommandSegmentDecoder final {
  public:
    CommandSegmentDecoder() = default;
    CommandSegmentDecoder(const CommandSegmentDecoder&) = delete;
    CommandSegmentDecoder& operator=(const CommandSegmentDecoder&) = delete;

    /**
     * @brief Acquires decode storage for every escaped segment of a validated @p line.
     * @return false when that storage cannot be allocated.
     */
    [[nodiscard]] bool prepare(std::string_view line);

    /**
     * @brief Returns @p segment of the prepared line as decode_command_segment() decodes it.
     *
     * The text stays valid until the next call or until this object is destroyed. It is a
     * bounded view, borrowed from @p segment or decoded into this object, and has no trailing
     * zero.
     * @return false for malformed text or a segment larger than the prepared storage.
     */
    [[nodiscard]] bool text(std::string_view segment, std::string_view& text);

  private:
#if defined(NEWMOTA_IMAGE_SAFEBOOT)
    std::array<char, kMaximumCommandSegmentLength> storage_{};
    static constexpr std::size_t capacity_ = kMaximumCommandSegmentLength;
#else
    std::unique_ptr<char[]> storage_;
    std::size_t capacity_{};
#endif
};

/**
 * @brief Parses and runs command lines.
 *
 * It runs only on the application main loop: every transport hands its lines to that loop,
 * and the processor's state (nesting depth, mirror and decode storage) is not shared with
 * other tasks.
 */
class CommandProcessor final {
  public:
    /**
     * @brief Binds the processor to the services selected for this image.
     */
    constexpr CommandProcessor(Settings& settings, RestartController& restart, PowerService& power
#if USE_TIME
        ,
        TimeService& time
#endif
#if USE_BERRY
        ,
        BerryService& berry
#endif
        ,
        BootCounter* boot_counter = nullptr
#if USE_WIFI
        ,
        NetworkService* network = nullptr
#endif
#if USE_OTA_PULL
        ,
        UrlUpdateService* url_update = nullptr
#endif
#if USE_WGET
        ,
        WgetService* wget = nullptr
#endif
#if USE_PING
        ,
        PingService* ping = nullptr
#endif
        )
        : settings_(settings), restart_(restart), power_(power)
#if USE_TIME
          ,
          time_(time)
#endif
#if USE_BERRY
          ,
          berry_(berry)
#endif
          ,
          boot_counter_(boot_counter)
#if USE_WIFI
          ,
          network_(network)
#endif
#if USE_OTA_PULL
          ,
          url_update_(url_update)
#endif
#if USE_WGET
          ,
          wget_(wget)
#endif
#if USE_PING
          ,
          ping_(ping)
#endif
    {
    }

#if USE_MQTT
    using MqttResultPublisher = bool (*)(void*, std::string_view, std::string_view);
    /** @brief Reports whether the publisher takes results at all, so idle MQTT costs nothing. */
    using MqttResultActive = bool (*)(void*);

    /**
     * @brief Mirrors visible JSON results without coupling command handlers to MQTT.
     *
     * While @p active reports true, each command line records its mirror in a payload buffer
     * allocated for that line (application images); a line that cannot get it is refused with
     * kCommandNoMemoryResponse before any segment runs.
     */
    void set_mqtt_result_publisher(
        MqttResultPublisher publisher, MqttResultActive active, void* context) {
        mqtt_result_publisher_ = publisher;
        mqtt_result_active_ = active;
        mqtt_result_context_ = context;
    }

    using MqttPublisher = bool (*)(void*, std::string_view, std::string_view, bool);

    void set_mqtt_publisher(MqttPublisher publisher, void* context) {
        mqtt_publisher_ = publisher;
        mqtt_publish_context_ = context;
    }
#endif
    /**
     * @brief Parses and executes one command line.
     * @return The command status and response disposition.
     */
    [[nodiscard]] CommandResult execute(std::string_view line, CommandSource source,
        CommandOutput& output, std::uint32_t* web_output_group = nullptr);

    /** @brief Reports whether execute() would refuse a line as nested too deeply. */
    [[nodiscard]] bool nesting_exhausted() const { return nesting_ > kMaximumCommandNesting; }

#if USE_DEFER
    /**
     * @brief Runs a deferred line with its original source. Nobody waits for the answer any
     * more, so MQTT-sourced lines also answer through the MQTT result mirror.
     */
    [[nodiscard]] CommandResult execute_deferred(
        std::string_view line, CommandSource source, CommandOutput& output);
#endif

  private:
    /**
     * @brief Implements command parsing with an optional forced response suppression.
     * @return The command status and response disposition.
     */
    [[nodiscard]] CommandResult execute_impl(
        std::string_view line, CommandSource source, CommandOutput& output, bool force_suppress);
    /** @brief Executes one already validated segment of a command chain. */
    static bool execute_chain_segment(void* context, std::string_view segment);
    /**
     * @brief Routes a normalized request to its owning subsystem.
     * @return The handler status, or unknown when no command matches.
     */
    [[nodiscard]] CommandStatus dispatch(const CommandRequest& request, CommandOutput& output);

#if USE_MQTT
    MqttResultPublisher mqtt_result_publisher_{};
    MqttResultActive mqtt_result_active_{};
    void* mqtt_result_context_{};
    MqttPublisher mqtt_publisher_{};
    void* mqtt_publish_context_{};
#endif
    Settings& settings_;
    RestartController& restart_;
    PowerService& power_;
#if USE_TIME
    TimeService& time_;
#endif
#if USE_BERRY
    BerryService& berry_;
#endif
    BootCounter* boot_counter_;
#if USE_WIFI
    NetworkService* network_;
#endif
#if USE_OTA_PULL
    UrlUpdateService* url_update_;
#endif
#if USE_WGET
    WgetService* wget_;
#endif
#if USE_PING
    PingService* ping_;
#endif
#if USE_DEFER
    bool deferred_{};
#endif
    /** @brief Command lines running now, the outermost included. */
    std::uint8_t nesting_{};
};

/**
 * @brief Parses Tasmota-style OFF, ON, and TOGGLE values.
 * @return The parsed state, or invalid for an unsupported payload.
 */
[[nodiscard]] CommandState parse_command_state(std::string_view payload);

/**
 * @brief Finds @p name in a packed command table, ignoring case, as Tasmota's GetCommandCode.
 *
 * @p names holds the names back to back, each ended by a zero byte, and the table ends with an
 * empty name. Names are compared where they are, in constant storage.
 * @return The entry's ordinal, or the number of entries when no entry matches.
 */
[[nodiscard]] std::size_t find_command(const char* names, std::string_view name);

/**
 * @brief Returns entry @p ordinal of a packed command table, a zero-terminated name inside it.
 *
 * Lets a response reuse the table's spelling instead of a second copy of the name.
 */
[[nodiscard]] const char* command_table_name(const char* names, std::size_t ordinal);

/**
 * @brief Declares a command table: `Ids`, an enum with one entry per name, and `names`, the
 * packed names for find_command().
 *
 * @p LIST is a macro that applies its argument to each command name, such as
 * `#define MY_COMMANDS(X) X(Mqtt) X(MqttHost)`. Commands of an optional feature go in a list
 * of their own that is empty without the feature. The enum ends with `count_`, which is also
 * what find_command() returns for an unknown name. The names are an inline variable, so a table
 * declared in a header is stored once.
 */
#define NEWMOTA_COMMAND_ID(name) name,
#define NEWMOTA_COMMAND_NAME(name) #name "\0"
#define NEWMOTA_COMMAND_TABLE(Ids, names, LIST)                                                    \
    enum class Ids : std::uint8_t { LIST(NEWMOTA_COMMAND_ID) count_ };                             \
    inline constexpr char names[] = "" LIST(NEWMOTA_COMMAND_NAME)

/**
 * @brief NEWMOTA_COMMAND_TABLE() for a table that Help lists: @p names has external linkage, so
 * the table must stand outside an unnamed namespace; command.cpp declares it.
 */
#define NEWMOTA_LISTED_COMMAND_TABLE(Ids, names, LIST)                                             \
    enum class Ids : std::uint8_t { LIST(NEWMOTA_COMMAND_ID) count_ };                             \
    extern constexpr char names[] = "" LIST(NEWMOTA_COMMAND_NAME)

/** @brief find_command() for a table declared with NEWMOTA_COMMAND_TABLE(). */
template <typename Ids>
[[nodiscard]] Ids find_command(const char* const names, const std::string_view name) {
    return static_cast<Ids>(find_command(names, name));
}

/** @brief command_table_name() for an entry of a table declared with NEWMOTA_COMMAND_TABLE(). */
template <typename Ids>
[[nodiscard]] const char* command_table_name(const char* const names, const Ids id) {
    return command_table_name(names, static_cast<std::size_t>(id));
}

} // namespace newmota
