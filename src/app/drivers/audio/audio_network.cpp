/*
  audio_network.cpp - Native audio HTTP source and microphone listener

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file audio_network.cpp
 * @brief Streams compressed audio through independent TCP owners and bounded framing.
 */
#include "drivers/audio/audio_network.h"
#include "drivers/audio/audio_codecs.h"
#include "newmota_features.h"
#include "newmota/log.h"
#include "newmota/platform/audio_network.h"
#include "newmota/platform/platform.h"
#include "support/number.h"
#include "support/http_url.h"
#include "support/text.h"
#if USE_BERRY_WEBCLIENT_TLS || USE_MQTT_TLS || USE_WGET_TLS
/** HTTPS streams use the TLS client wherever the build has one. */
#define NEWMOTA_AUDIO_TLS 1
#include "drivers/audio/audio_store.h"
#include "newmota/platform/tls_client.h"
#include "support/tls_fingerprint.h"
#else
#define NEWMOTA_AUDIO_TLS 0
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string_view>

namespace newmota::audio {
namespace {
using platform::TcpStream;
using platform::TcpStreamIoResult;
using platform::TcpStreamIoState;
using platform::TcpStreamOpenResult;
using platform::TcpStreamState;
using support::HttpUrl;
constexpr std::uint32_t kNetworkTimeoutMilliseconds = 15000;
/** @brief A body without data this long counts as a dead stream and reconnects. Tasmota
 * reconnects after 500 ms without data once its 16 KiB buffer has run dry; Newmota's queued
 * input and PCM last well under this.
 */
constexpr std::uint32_t kBodyStallMilliseconds = 2000;
/** @brief Reconnect attempts per interruption, as Tasmota's SetReconnect(5, ...). */
constexpr std::uint8_t kReconnectAttempts = 5;
/** @brief Redirects plus playlist entries followed from one URL, the redirect limit of the
 * Arduino HTTPClient that Tasmota's stream follows redirects with.
 */
constexpr std::uint8_t kMaximumHops = 10;
/** @brief A station list larger than this is not read further. */
constexpr std::uint32_t kPlaylistBodyLimitBytes = 16384;
constexpr std::size_t kMaximumHeaderBytes = 2048;
constexpr std::size_t kRequestBufferBytes = HttpUrl::kTargetCapacity + HttpUrl::kHostCapacity + 128;
constexpr std::size_t kNetworkReadBufferBytes = 1024;
constexpr std::size_t kChunkLineBytes = 96;
constexpr std::size_t kServerResponseBytes = 256;
constexpr std::size_t kChunkHeaderBytes = 12;
constexpr std::size_t kListenerReadBufferBytes = 256;
constexpr std::size_t kChunkPayloadBytes = 1024;
constexpr std::uint32_t kIcyMetadataLengthUnitBytes = 16;
/** Leading metadata bytes kept for parsing; stations put StreamTitle first. */
constexpr std::size_t kIcyMetadataCaptureBytes = 256;
constexpr std::size_t kIcyTextBytes = 128;
constexpr std::string_view kIcyTitleStart = "StreamTitle='";
constexpr std::string_view kIcyTitleEnd = "';";
constexpr std::size_t kHttpVersionOffset = 9;
constexpr std::size_t kIcyStatusPrefixBytes = 4;
constexpr std::size_t kHttpStatusCodeBytes = 3;
constexpr std::string_view kHttpCrlf = "\r\n";
constexpr std::string_view kHttpHeaderTerminator = "\r\n\r\n";
constexpr std::string_view kUtf8ByteOrderMark = "\xEF\xBB\xBF";

/** @brief A station list instead of audio, recognized by Content-Type or URL suffix. */
enum class Playlist : std::uint8_t { none, m3u, pls };

/** @brief The network source's working state, allocated (PSRAM first) only while a stream
 * runs. `url` is the request target, which redirects and playlist entries replace; `origin`
 * is the configured URL that a reconnect starts from again.
 */
struct Radio {
    enum class Phase : std::uint8_t {
        reopening,
        connecting,
        handshaking,
        request,
        headers,
        body,
        ended,
        failed
    };
    enum class Chunk : std::uint8_t { size, bytes, cr, lf, trailers, ended };
    TcpStream stream{};
#if NEWMOTA_AUDIO_TLS
    platform::TlsClient tls{};
#endif
    Phase phase{Phase::reopening};
    Chunk chunk{Chunk::size};
    Result failure{Result::io_error};
    HttpUrl url{}, next{};
    std::array<char, kAudioLocationBytes> origin{};
    std::array<char, kRequestBufferBytes> request{};
    /** Response headers, then the current playlist line. */
    std::array<char, kMaximumHeaderBytes> headers{};
    std::array<std::uint8_t, kNetworkReadBufferBytes> raw{};
    std::array<char, kChunkLineBytes> chunk_line{};
    std::size_t request_size{}, sent{}, header_size{}, raw_size{}, raw_offset{}, line_size{};
    std::uint32_t progress{}, content_remaining{}, chunk_remaining{}, meta_interval{}, meta_audio{},
        meta_remaining{}, playlist_bytes{};
    std::size_t trailers{}, metadata_size{};
    /** Attempts since the stream was interrupted; reset once body data flows again. */
    std::uint8_t attempts{};
    /** Redirects and playlist entries followed since the origin URL was opened. */
    std::uint8_t hops{};
    Playlist playlist{};
    bool chunked{}, content_length{}, meta_length{}, line_overflow{}, tls_ready{};
    /** The body has started once, so an interruption reconnects instead of failing. */
    bool streamed{};
    std::array<char, kIcyMetadataCaptureBytes> metadata{};
    /** NUL-terminated `icy-name` header and latest StreamTitle. */
    std::array<char, kIcyTextBytes> station{}, title{};
};

Radio* radio{};

/** @brief Copies text up to a NUL without splitting a UTF-8 sequence at the cut. */
void copy_text(std::array<char, kIcyTextBytes>& target, std::string_view text) {
    text = text.substr(0, text.find('\0'));
    auto size = std::min(text.size(), target.size() - 1);
    if (size < text.size())
        while (size && (static_cast<unsigned char>(text[size]) & 0xC0U) == 0x80U)
            --size;
    std::copy_n(text.data(), size, target.data());
    target[size] = '\0';
}

/** @brief Takes StreamTitle from a complete metadata block; a block without one keeps it. */
void icy_metadata(Radio& r) {
    const std::string_view text{r.metadata.data(), r.metadata_size};
    const auto start = text.find(kIcyTitleStart);
    if (start == std::string_view::npos)
        return;
    const auto value = text.substr(start + kIcyTitleStart.size());
    copy_text(r.title, value.substr(0, value.find(kIcyTitleEnd)));
}

bool decimal(std::string_view value, std::uint32_t& number) {
    return support::parse_unsigned_decimal(
        support::trim_ascii(value), std::numeric_limits<std::uint32_t>::max(), number);
}

/** @brief Ends the stream with @p result; radio_read reports it from now on. */
Io fail(Radio& r, Result result) {
    r.phase = Radio::Phase::failed;
    r.failure = result;
    return {result};
}

/** @brief Clears the per-response parsing state before the next request. */
void reset_response(Radio& r) {
    r.chunk = Radio::Chunk::size;
    r.sent = r.header_size = r.raw_size = r.raw_offset = r.line_size = r.trailers = 0;
    r.metadata_size = 0;
    r.content_remaining = r.chunk_remaining = r.meta_interval = r.meta_audio = r.meta_remaining = 0;
    r.playlist_bytes = 0;
    r.playlist = Playlist::none;
    r.chunked = r.content_length = r.meta_length = r.line_overflow = false;
}

/** @brief Closes TLS (sending close_notify where it can) and TCP; TCP reports idle once done. */
void close_transport(Radio& r) {
#if NEWMOTA_AUDIO_TLS
    if (r.tls_ready)
        r.tls.close_notify();
    r.tls.close();
    r.tls_ready = false;
#endif
    if (r.stream.close) // unset when the URL was rejected before any connection
        r.stream.close(r.stream.context);
}

/** @brief Starts TLS when the URL needs it, then opens TCP to the current URL. */
Result open_transport(Radio& r, std::uint32_t now) {
    const auto count =
        r.url.port == r.url.default_port()
            ? std::snprintf(r.request.data(), r.request.size(),
                  "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nIcy-MetaData: "
                  "1\r\nUser-Agent: Newmota\r\n\r\n",
                  r.url.target.data(), r.url.host.data())
            : std::snprintf(r.request.data(), r.request.size(),
                  "GET %s HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\nIcy-MetaData: "
                  "1\r\nUser-Agent: Newmota\r\n\r\n",
                  r.url.target.data(), r.url.host.data(), unsigned(r.url.port));
    if (count < 0 || static_cast<std::size_t>(count) >= r.request.size())
        return Result::invalid_argument;
    r.request_size = static_cast<std::size_t>(count);
    reset_response(r);
    if (r.url.secure) {
#if NEWMOTA_AUDIO_TLS
        platform::TlsKeyPins pins{};
        pins.slots = stored_settings().tls_fingerprints;
        const bool pinned =
            pins.slots[0] != platform::TlsDigest{} || pins.slots[1] != platform::TlsDigest{};
        const auto started = pinned ? r.tls.start(r.stream, r.url.host.data(), pins)
                                    : r.tls.start_ca(r.stream, r.url.host.data());
        if (started != platform::TlsStartResult::started) {
            if (started == platform::TlsStartResult::time_unavailable)
                AddLog(LogLevel::error, "I2S: TLS CA validation requires valid UTC");
            else
                AddLog(LogLevel::error, started == platform::TlsStartResult::no_memory
                                            ? "I2S: no memory for a TLS session"
                                            : "I2S: TLS session could not start");
            return started == platform::TlsStartResult::no_memory ? Result::no_memory
                                                                  : Result::tls_error;
        }
#else
        AddLog(LogLevel::error, "I2S: HTTPS streams need a build with TLS");
        return Result::unsupported;
#endif
    }
    const auto opened = r.stream.open(r.stream.context, r.url.host.data(), r.url.port, false);
    if (opened != TcpStreamOpenResult::accepted) {
        close_transport(r);
        return opened == TcpStreamOpenResult::busy ? Result::busy : Result::io_error;
    }
    r.phase = Radio::Phase::connecting;
    r.progress = now;
    return Result::success;
}

/** @brief Handles an interrupted stream as Tasmota's AudioFileSourceHTTPStream does: once the
 * body has played, a closed, failed or stalled connection reopens the configured URL (and its
 * redirects) again, up to kReconnectAttempts times in a row; the decoder resynchronizes on the
 * new data. A stream that never reached its body, or that runs out of attempts, fails.
 */
Io interrupted(Radio& r, std::uint32_t now) {
    if (!r.streamed || r.attempts >= kReconnectAttempts) {
        if (r.streamed)
            AddLog(LogLevel::error, "I2S: stream lost, %u reconnects failed", unsigned(r.attempts));
        close_transport(r);
        return fail(r, Result::io_error);
    }
    ++r.attempts;
    AddLog(LogLevel::info, "I2S: stream interrupted, reconnect %u of %u", unsigned(r.attempts),
        unsigned(kReconnectAttempts));
    close_transport(r);
    if (!r.url.parse(r.origin.data()))
        return fail(r, Result::invalid_argument);
    r.hops = 0;
    r.phase = Radio::Phase::reopening;
    r.progress = now;
    return {};
}

/** @brief Opens r.next, the target of a redirect or playlist entry, within the hop bound. */
Io follow(Radio& r, std::uint32_t now, const char* what) {
    if (++r.hops > kMaximumHops) {
        AddLog(LogLevel::error, "I2S: more than %u redirects and playlist entries",
            unsigned(kMaximumHops));
        close_transport(r);
        return fail(r, Result::redirect_limit);
    }
    // As the Berry webclient, a secure stream never continues in plaintext.
    if (r.url.secure && !r.next.secure) {
        AddLog(LogLevel::error, "I2S: %s from HTTPS to HTTP refused", what);
        close_transport(r);
        return fail(r, Result::io_error);
    }
    AddLog(LogLevel::info, "I2S: %s to %s://%s%s", what, r.next.secure ? "https" : "http",
        r.next.host.data(), r.next.target.data());
    close_transport(r);
    r.url = r.next;
    r.phase = Radio::Phase::reopening;
    r.progress = now;
    return {};
}

bool ends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() &&
           support::ascii_iequals(text.substr(text.size() - suffix.size()), suffix);
}

/** @brief Classifies a 200 response body by Content-Type, else by the URL path's suffix. */
Playlist playlist_kind(const Radio& r, std::string_view type) {
    type = support::trim_ascii(type.substr(0, type.find(';')));
    if (support::ascii_iequals(type, "audio/x-mpegurl") ||
        support::ascii_iequals(type, "audio/mpegurl") ||
        support::ascii_iequals(type, "application/vnd.apple.mpegurl") ||
        support::ascii_iequals(type, "application/x-mpegurl"))
        return Playlist::m3u;
    if (support::ascii_iequals(type, "audio/x-scpls") ||
        support::ascii_iequals(type, "audio/scpls"))
        return Playlist::pls;
    if (support::ascii_iequals(type.substr(0, 6), "audio/"))
        return Playlist::none; // an audio stream, whatever its URL looks like
    const std::string_view target{r.url.target.data()};
    const auto path = target.substr(0, target.find('?'));
    if (ends_with(path, ".m3u") || ends_with(path, ".m3u8"))
        return Playlist::m3u;
    if (ends_with(path, ".pls"))
        return Playlist::pls;
    return Playlist::none;
}

/** @brief Outcome of a complete response header block. */
enum class Response : std::uint8_t { body, redirect, invalid, status };

/** @brief Accepts HTTP/ICY 200 with understood framing, or a redirect with its Location
 * resolved into r.next. The status code is left in @p code.
 */
Response response_headers(Radio& r, unsigned& code) {
    const std::string_view headers{r.headers.data(), r.header_size};
    const auto first = headers.find(kHttpCrlf);
    code = 0;
    if (first == std::string_view::npos)
        return Response::invalid;
    const auto status = headers.substr(0, first);
    const auto code_offset = status.substr(0, kHttpVersionOffset) == "HTTP/1.0 " ||
                                     status.substr(0, kHttpVersionOffset) == "HTTP/1.1 "
                                 ? kHttpVersionOffset
                             : status.substr(0, kIcyStatusPrefixBytes) == "ICY "
                                 ? kIcyStatusPrefixBytes
                                 : 0U;
    std::uint32_t parsed{};
    if (!code_offset ||
        !support::parse_unsigned_decimal(
            status.substr(code_offset, kHttpStatusCodeBytes), 999, parsed) ||
        (status.size() != code_offset + kHttpStatusCodeBytes &&
            status[code_offset + kHttpStatusCodeBytes] != ' '))
        return Response::invalid;
    code = parsed;
    const bool redirect = code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
    if (code != 200 && !redirect)
        return Response::status;
    std::string_view type, location;
    for (auto offset = first + kHttpCrlf.size(); offset + kHttpCrlf.size() <= headers.size();) {
        const auto end = headers.find(kHttpCrlf, offset);
        if (end == std::string_view::npos)
            return Response::invalid;
        if (end == offset)
            break;
        const auto line = headers.substr(offset, end - offset);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos)
            return Response::invalid;
        const auto name = line.substr(0, colon);
        const auto value = support::trim_ascii(line.substr(colon + 1));
        if (support::ascii_iequals(name, "Location")) {
            location = value;
        } else if (support::ascii_iequals(name, "Content-Type")) {
            type = value;
        } else if (support::ascii_iequals(name, "Transfer-Encoding")) {
            if (r.chunked || !support::ascii_iequals(value, "chunked"))
                return Response::invalid;
            r.chunked = true;
        } else if (support::ascii_iequals(name, "Content-Length")) {
            if (r.content_length || !decimal(value, r.content_remaining))
                return Response::invalid;
            r.content_length = true;
        } else if (support::ascii_iequals(name, "Content-Encoding")) {
            if (!support::ascii_iequals(value, "identity"))
                return Response::invalid;
        } else if (support::ascii_iequals(name, "icy-metaint")) {
            if (r.meta_interval || !decimal(value, r.meta_interval) || !r.meta_interval)
                return Response::invalid;
        } else if (support::ascii_iequals(name, "icy-name")) {
            copy_text(r.station, value);
        }
        offset = end + kHttpCrlf.size();
    }
    if (redirect) // the reference may be relative to the URL that answered
        return r.next.parse(location, &r.url) ? Response::redirect : Response::invalid;
    if (r.chunked && r.content_length)
        return Response::invalid;
    r.playlist = playlist_kind(r, type);
    if (r.playlist != Playlist::none)
        r.meta_interval = 0;
    if (r.content_length && !r.content_remaining)
        r.phase = Radio::Phase::ended;
    return Response::body;
}

/** @brief Decodes one transfer byte; returns true only for an audio/ICY payload byte. */
bool body_byte(Radio& r, std::uint8_t byte, bool& payload) {
    payload = false;
    if (!r.chunked) {
        if (r.content_length) {
            if (!r.content_remaining)
                return false;
            if (--r.content_remaining == 0)
                r.phase = Radio::Phase::ended;
        }
        payload = true;
        return true;
    }
    switch (r.chunk) {
    case Radio::Chunk::size:
        if (byte == '\n') {
            if (!r.line_size || r.chunk_line[r.line_size - 1] != '\r')
                return false;
            std::string_view line{r.chunk_line.data(), r.line_size - 1};
            line = line.substr(0, line.find(';'));
            if (line.empty())
                return false;
            std::uint32_t length{};
            for (const auto c : line) {
                const auto digit = c >= '0' && c <= '9'   ? c - '0'
                                   : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                   : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                          : -1;
                if (digit < 0 || length > (std::numeric_limits<std::uint32_t>::max() -
                                              static_cast<unsigned>(digit)) /
                                              16)
                    return false;
                length = length * 16 + static_cast<unsigned>(digit);
            }
            r.line_size = 0;
            r.chunk_remaining = length;
            r.chunk = length ? Radio::Chunk::bytes : Radio::Chunk::trailers;
        } else {
            if (r.line_size == r.chunk_line.size())
                return false;
            r.chunk_line[r.line_size++] = static_cast<char>(byte);
        }
        return true;
    case Radio::Chunk::bytes:
        payload = true;
        if (--r.chunk_remaining == 0)
            r.chunk = Radio::Chunk::cr;
        return true;
    case Radio::Chunk::cr:
        if (byte != '\r')
            return false;
        r.chunk = Radio::Chunk::lf;
        return true;
    case Radio::Chunk::lf:
        if (byte != '\n')
            return false;
        r.chunk = Radio::Chunk::size;
        return true;
    case Radio::Chunk::trailers:
        if (++r.trailers > kMaximumHeaderBytes)
            return false;
        if (byte == '\n') {
            if (r.line_size == 1 && r.chunk_line[0] == '\r') {
                r.phase = Radio::Phase::ended;
                r.chunk = Radio::Chunk::ended;
            }
            r.line_size = 0;
        } else {
            if (r.line_size == r.chunk_line.size())
                return false;
            r.chunk_line[r.line_size++] = static_cast<char>(byte);
        }
        return true;
    case Radio::Chunk::ended:
        return false;
    }
    return false;
}

/** @brief Takes the first stream URL from one complete playlist line: the first non-comment
 * M3U line, or the first PLS `FileN=` entry. HLS (`#EXT-X-` tags) is not a station list.
 * @return The result to report, success to continue, or a follow request in r.next.
 */
Result playlist_line(Radio& r, bool& found) {
    found = false;
    auto line = support::trim_ascii(std::string_view{r.headers.data(), r.line_size});
    if (line.substr(0, kUtf8ByteOrderMark.size()) == kUtf8ByteOrderMark)
        line.remove_prefix(kUtf8ByteOrderMark.size());
    if (line.empty())
        return Result::success;
    std::string_view entry;
    if (r.playlist == Playlist::m3u) {
        if (line.substr(0, 7) == "#EXT-X-") {
            AddLog(LogLevel::error, "I2S: HLS playlists are not supported");
            return Result::unsupported;
        }
        if (line.front() == '#')
            return Result::success;
        entry = line;
    } else {
        const auto equals = line.find('=');
        const auto key = line.substr(0, equals);
        if (equals == std::string_view::npos || key.size() <= 4 ||
            !support::ascii_iequals(key.substr(0, 4), "File") ||
            key.substr(4).find_first_not_of("0123456789") != std::string_view::npos)
            return Result::success;
        entry = support::trim_ascii(line.substr(equals + 1));
    }
    // A relative entry resolves against the list's own URL; other schemes are skipped.
    found = r.next.parse(entry, &r.url);
    return Result::success;
}

/** @brief Collects playlist body bytes into lines and follows the first stream URL. */
Io playlist_byte(Radio& r, std::uint8_t byte, std::uint32_t now) {
    if (++r.playlist_bytes > kPlaylistBodyLimitBytes) {
        AddLog(LogLevel::error, "I2S: playlist without stream URL");
        close_transport(r);
        return fail(r, Result::playlist_empty);
    }
    if (byte != '\n' && byte != '\r') {
        if (r.line_size + 1 < r.headers.size())
            r.headers[r.line_size++] = static_cast<char>(byte);
        else
            r.line_overflow = true;
        return {};
    }
    bool found{};
    const auto result = r.line_overflow ? Result::success : playlist_line(r, found);
    r.line_size = 0;
    r.line_overflow = false;
    if (result != Result::success) {
        close_transport(r);
        return fail(r, result);
    }
    return found ? follow(r, now, "playlist entry") : Io{};
}

/** @brief The list body ended: its last line may still hold the entry. */
Io playlist_end(Radio& r, std::uint32_t now) {
    if (!r.line_overflow && r.line_size) {
        bool found{};
        const auto result = playlist_line(r, found);
        r.line_size = 0;
        if (result != Result::success) {
            close_transport(r);
            return fail(r, result);
        }
        if (found)
            return follow(r, now, "playlist entry");
    }
    AddLog(LogLevel::error, "I2S: playlist without stream URL");
    close_transport(r);
    return fail(r, Result::playlist_empty);
}

#if NEWMOTA_AUDIO_TLS
/**
 * @brief Logs why the handshake ended and the server's key, ready to pin. A key matching no
 * pin fails without retrying.
 */
Io handshake_failed(Radio& r, TcpStreamIoState state, std::uint32_t now) {
    platform::TlsDigest key{};
    const bool key_seen = r.tls.server_key(key);
    if (key_seen) {
        bool pin_mode = false;
        bool pinned = false;
        for (const auto& slot : stored_settings().tls_fingerprints) {
            pin_mode |= slot != platform::TlsDigest{};
            pinned |= slot == key;
        }
        if (pin_mode && !pinned) {
            AddLog(LogLevel::error,
                "I2S: TLS fingerprint mismatch, server fingerprint: %s (set I2SFingerprint1)",
                support::fingerprint_text(key).data());
            close_transport(r);
            return fail(r, Result::tls_error);
        }
    }
    const int error = r.tls.last_error();
    if (state == TcpStreamIoState::closed && error == 0)
        AddLog(LogLevel::error, "I2S: TLS connection closed during the handshake");
    else
        AddLog(LogLevel::error, "I2S: TLS handshake failed, error %d%s%s", error,
            key_seen ? ", server fingerprint: " : "",
            key_seen ? support::fingerprint_text(key).data() : "");
    if (r.streamed)
        return interrupted(r, now);
    close_transport(r);
    return fail(r, Result::tls_error);
}
#endif

TcpStreamIoResult transport_read(Radio& r) {
#if NEWMOTA_AUDIO_TLS
    if (r.url.secure) {
        const auto before = r.tls.received();
        auto read = r.tls.read(r.raw.data(), r.raw.size());
        if (read.state == TcpStreamIoState::failed && r.tls.last_error() != 0)
            AddLog(LogLevel::error, "I2S: TLS error %d", r.tls.last_error());
        // Part of a record (up to 16 KiB) is progress too, so a slow record is no stall.
        if (read.state == TcpStreamIoState::would_block && r.tls.received() != before)
            read.state = TcpStreamIoState::progressed;
        return read;
    }
#endif
    return r.stream.read(r.stream.context, r.raw.data(), r.raw.size());
}

TcpStreamIoResult transport_write(Radio& r, const std::uint8_t* data, std::size_t size) {
#if NEWMOTA_AUDIO_TLS
    if (r.url.secure) {
        if (r.tls.receive_pending())
            return {TcpStreamIoState::would_block, 0U};
        const auto written = r.tls.write(data, size);
        if (written.state != TcpStreamIoState::progressed)
            return written;
        // Each write ends its record; one the stream cannot take yet leaves with the next call.
        const auto flushed = r.tls.flush();
        if (flushed != TcpStreamIoState::progressed && flushed != TcpStreamIoState::would_block)
            return {flushed, 0U};
        return written;
    }
#endif
    return r.stream.write(r.stream.context, data, size);
}

Io radio_read(void*, std::uint8_t* output, std::size_t capacity) {
    if (!radio)
        return {Result::io_error};
    auto& r = *radio;
    const auto now = platform::monotonic_milliseconds();
    if (r.phase == Radio::Phase::ended)
        return {Result::success, 0, true};
    if (r.phase == Radio::Phase::failed)
        return {r.failure};
    if (r.phase != Radio::Phase::body && now - r.progress >= kNetworkTimeoutMilliseconds)
        return interrupted(r, now);
    const auto state = r.stream.state(r.stream.context);
    if (r.phase == Radio::Phase::reopening) {
        if (state != TcpStreamState::idle)
            return {}; // the previous connection is still closing
        const auto opened = open_transport(r, now);
        if (opened == Result::success)
            return {};
        if (opened == Result::io_error || opened == Result::busy)
            return interrupted(r, now);
        return fail(r, opened);
    }
    if (r.phase == Radio::Phase::connecting) {
        if (state == TcpStreamState::connecting)
            return {};
        if (state != TcpStreamState::connected)
            return interrupted(r, now);
        r.phase = r.url.secure ? Radio::Phase::handshaking : Radio::Phase::request;
        r.progress = now;
    }
#if NEWMOTA_AUDIO_TLS
    if (r.phase == Radio::Phase::handshaking) {
        if (state != TcpStreamState::connected) {
            AddLog(LogLevel::error, "I2S: TLS connection closed during the handshake");
            return interrupted(r, now);
        }
        const auto progress = r.tls.handshake();
        if (progress == TcpStreamIoState::would_block)
            return {};
        if (progress != TcpStreamIoState::progressed)
            return handshake_failed(r, progress, now);
        r.tls_ready = true;
        platform::TlsDigest key{};
        if (r.tls.server_key(key))
            AddLog(LogLevel::info, "I2S: Server fingerprint: %s",
                support::fingerprint_text(key).data());
        r.phase = Radio::Phase::request;
        r.progress = now;
    }
#endif
    if (r.phase == Radio::Phase::request) {
        const auto sent =
            transport_write(r, reinterpret_cast<const std::uint8_t*>(r.request.data()) + r.sent,
                r.request_size - r.sent);
        if (sent.state == TcpStreamIoState::progressed) {
            r.sent += sent.size;
            r.progress = now;
        } else if (sent.state != TcpStreamIoState::would_block)
            return interrupted(r, now);
        if (r.sent == r.request_size)
            r.phase = Radio::Phase::headers;
        return {};
    }
    if (r.raw_offset == r.raw_size) {
        const auto read = transport_read(r);
        if (read.state == TcpStreamIoState::would_block) {
            if (r.phase == Radio::Phase::body && r.playlist != Playlist::none &&
                now - r.progress >= kNetworkTimeoutMilliseconds)
                return playlist_end(r, now);
            // Only an empty socket counts as a stall, never a late application poll.
            if (r.phase == Radio::Phase::body && now - r.progress >= kBodyStallMilliseconds &&
                r.playlist == Playlist::none)
                return interrupted(r, now);
            return {};
        }
        if (read.state != TcpStreamIoState::progressed) {
            // A close-delimited list ends here; an endless audio body reconnects, as Tasmota.
            if (r.phase == Radio::Phase::body && r.playlist != Playlist::none)
                return playlist_end(r, now);
            return interrupted(r, now);
        }
        r.raw_size = read.size;
        r.raw_offset = 0;
        r.progress = now;
    }
    Io result{};
    while (r.raw_offset < r.raw_size && result.count < capacity && r.phase != Radio::Phase::ended) {
        const auto byte = r.raw[r.raw_offset++];
        if (r.phase == Radio::Phase::headers) {
            if (r.header_size == r.headers.size())
                return fail(r, Result::io_error);
            r.headers[r.header_size++] = static_cast<char>(byte);
            if (r.header_size >= kHttpHeaderTerminator.size() &&
                std::memcmp(r.headers.data() + r.header_size - kHttpHeaderTerminator.size(),
                    kHttpHeaderTerminator.data(), kHttpHeaderTerminator.size()) == 0) {
                r.phase = Radio::Phase::body;
                unsigned code{};
                switch (response_headers(r, code)) {
                case Response::body:
                    break;
                case Response::redirect:
                    return follow(r, now, "redirect");
                case Response::status:
                    AddLog(LogLevel::error, "I2S: HTTP status %u", code);
                    return r.streamed ? interrupted(r, now) : fail(r, Result::io_error);
                case Response::invalid:
                    AddLog(LogLevel::error, "I2S: invalid HTTP response");
                    return r.streamed ? interrupted(r, now) : fail(r, Result::io_error);
                }
            }
            continue;
        }
        bool payload{};
        if (!body_byte(r, byte, payload))
            return fail(r, Result::io_error);
        if (!payload)
            continue;
        if (r.playlist != Playlist::none) {
            const auto step = playlist_byte(r, byte, now);
            if (step.result != Result::success || r.phase != Radio::Phase::body)
                return step;
            continue;
        }
        if (r.meta_remaining) {
            if (r.metadata_size < r.metadata.size())
                r.metadata[r.metadata_size++] = static_cast<char>(byte);
            if (--r.meta_remaining == 0)
                icy_metadata(r);
            continue;
        }
        if (r.meta_length) {
            r.meta_remaining = std::uint32_t(byte) * kIcyMetadataLengthUnitBytes;
            r.meta_length = false;
            r.meta_audio = 0;
            r.metadata_size = 0;
            continue;
        }
        output[result.count++] = byte;
        r.streamed = true;
        r.attempts = 0;
        if (r.meta_interval && ++r.meta_audio == r.meta_interval)
            r.meta_length = true;
    }
    if (r.phase == Radio::Phase::ended && r.playlist != Playlist::none)
        return playlist_end(r, now);
    result.eof = r.phase == Radio::Phase::ended;
    return result;
}

/** @brief Frees the radio and its TLS session; TCP finishes closing on its own. */
void radio_close(void*) {
    if (!radio)
        return;
    close_transport(*radio);
    platform::delete_large(radio);
    radio = nullptr;
}

/** @brief One listener client's working state, allocated (PSRAM first) when the client
 * connects and freed once its connection and capture session have closed.
 */
struct Server {
    enum class Phase : std::uint8_t { request, response, streaming, closing };
    TcpStream stream{};
    Phase phase{Phase::request};
    Handle session{};
    std::array<char, kMaximumHeaderBytes> request{};
    std::array<char, kServerResponseBytes> response{};
    /** One complete HTTP chunk (size line, payload, CRLF), sent with a single write. */
    std::array<std::uint8_t, kChunkHeaderBytes + kChunkPayloadBytes + 2> chunk{};
    std::size_t request_size{}, response_size{}, response_offset{}, chunk_size{}, chunk_offset{},
        end_offset{};
    std::uint32_t progress{};
    bool attaching{}, attached{}, finishing{};
};

Server* server{};

/** @brief Frees the client state; its capture session has already stopped. */
void free_server() {
    platform::delete_large(server);
    server = nullptr;
}

/** @brief Sends the pending chunk; returns false only on a socket failure. */
bool flush_chunk(Server& s) {
    if (s.chunk_offset == s.chunk_size)
        return true;
    const auto sent = s.stream.write(
        s.stream.context, s.chunk.data() + s.chunk_offset, s.chunk_size - s.chunk_offset);
    if (sent.state == TcpStreamIoState::progressed) {
        s.chunk_offset += sent.size;
        s.progress = platform::monotonic_milliseconds();
    } else if (sent.state != TcpStreamIoState::would_block)
        return false;
    return true;
}

/** @brief Frames caller bytes as one HTTP chunk and sends it with a single write.
 * The payload is copied, so the caller's buffer is never retained.
 */
Io stream_write(void* context, const std::uint8_t* bytes, std::size_t size) {
    auto& s = *static_cast<Server*>(context);
    if (s.phase != Server::Phase::streaming)
        return {};
    if (s.stream.state(s.stream.context) != TcpStreamState::connected || !flush_chunk(s))
        return {Result::io_error};
    if (s.chunk_offset != s.chunk_size || !size)
        return {};
    const auto amount = std::min<std::size_t>(size, kChunkPayloadBytes);
    const auto length = std::snprintf(
        reinterpret_cast<char*>(s.chunk.data()), kChunkHeaderBytes, "%x\r\n", unsigned(amount));
    if (length < 0 || static_cast<std::size_t>(length) >= kChunkHeaderBytes)
        return {Result::io_error};
    std::memcpy(s.chunk.data() + length, bytes, amount);
    s.chunk[length + amount] = '\r';
    s.chunk[length + amount + 1U] = '\n';
    s.chunk_size = static_cast<std::size_t>(length) + amount + kHttpCrlf.size();
    s.chunk_offset = 0;
    if (!flush_chunk(s))
        return {Result::io_error};
    return {Result::success, amount};
}

void stream_close(void* context) {
    static_cast<Server*>(context)->attached = false;
}

Result endpoint(const Config& config, bool input, Endpoint& opened) {
    opened = {};
    if (input && config.source == Source::network) {
        if (radio)
            return Result::busy;
        // The working state exists only while a stream runs, in PSRAM when there is some.
        radio = platform::new_large<Radio>();
        if (!radio)
            return Result::no_memory;
        auto& r = *radio;
        std::copy_n(config.location.data(), r.origin.size(), r.origin.data());
        r.origin.back() = '\0';
        auto result = r.url.parse(r.origin.data()) ? Result::success : Result::invalid_argument;
        if (result == Result::success) {
            r.stream = platform::audio_tcp_stream();
            result = open_transport(r, platform::monotonic_milliseconds());
        }
        if (result != Result::success) {
            radio_close(nullptr);
            return result;
        }
        opened = {radio, radio_read, nullptr, radio_close};
        return Result::success;
    }
    if (!input && config.sink == Sink::network && server && server->attaching &&
        !server->attached) {
        server->attached = true;
        opened = {server, nullptr, stream_write, stream_close};
        return Result::success;
    }
    return Result::unsupported;
}

Result control(bool enabled) {
    if (!enabled && server) {
        const auto stopped = stop(server->session);
        if (stopped != Result::success)
            return stopped;
        free_server();
    }
    return platform::audio_listen(enabled) ? Result::success : Result::io_error;
}

/** @brief Stops the client's session and closes its connection; a session that fails to
 * stop keeps the client state, which retries from the closing phase.
 */
void close_server() {
    auto& s = *server;
    const auto released = stop(s.session);
    if (s.stream.close)
        s.stream.close(s.stream.context);
    if (released != Result::success) {
        s.phase = Server::Phase::closing;
        return;
    }
    free_server();
}

/** @brief Sends as much of the pending response as the socket accepts.
 * @return False if the connection failed.
 */
bool send_response() {
    auto& s = *server;
    const auto sent = s.stream.write(s.stream.context,
        reinterpret_cast<const std::uint8_t*>(s.response.data()) + s.response_offset,
        s.response_size - s.response_offset);
    if (sent.state == TcpStreamIoState::progressed) {
        s.response_offset += sent.size;
        s.progress = platform::monotonic_milliseconds();
        if (s.response_offset == s.response_size)
            s.phase = s.finishing ? Server::Phase::closing : Server::Phase::streaming;
        return true;
    }
    return sent.state == TcpStreamIoState::would_block;
}

/** @brief Starts capture only after a complete bounded request chooses its compiled encoder.
 * The response goes out in the same pass, so audio chunks follow the headers at once.
 */
void serve_request() {
    auto& s = *server;
    const std::string_view request{s.request.data(), s.request_size};
    const auto end = request.find("\r\n");
    const auto line = request.substr(0, end);
    Codec codec{};
    bool valid = true;
    if (line == "GET /stream.mp3 HTTP/1.1" || line == "GET /stream.mp3 HTTP/1.0" ||
        line == "GET /stream.m3a HTTP/1.1" || line == "GET /stream.m3a HTTP/1.0")
        codec = Codec::mp3;
    else if (line == "GET /stream.webm HTTP/1.1" || line == "GET /stream.webm HTTP/1.0")
        codec = Codec::opus;
    else
        valid = false;
    auto config = command_config();
    config.source = Source::microphone;
    config.sink = Sink::network;
    config.codec = codec;
    config.loop = false;
    s.attaching = true;
    const auto opened = valid ? start(config, s.session) : Result::invalid_argument;
    s.attaching = false;
    if (opened == Result::success) {
        const auto length = std::snprintf(s.response.data(), s.response.size(),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\nCache-Control: "
            "no-store\r\nConnection: close\r\n\r\n",
            codec == Codec::mp3 ? "audio/mpeg" : "audio/webm; codecs=opus");
        s.response_size = length > 0 ? static_cast<std::size_t>(length) : 0;
    } else {
        const auto* response =
            valid ? "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: "
                    "close\r\n\r\n"
                  : "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        s.response_size = std::strlen(response);
        std::copy_n(response, s.response_size, s.response.data());
        s.finishing = true;
    }
    s.phase = Server::Phase::response;
    s.progress = platform::monotonic_milliseconds();
    if (!send_response())
        close_server();
}
} // namespace

std::string_view network_station() {
    return radio ? std::string_view{radio->station.data()} : std::string_view{};
}

std::string_view network_title() {
    return radio ? std::string_view{radio->title.data()} : std::string_view{};
}

void initialize_network() {
    (void)register_endpoint_provider(endpoint);
    set_stream_control(control);
}

void poll_network() {
    if (!stream_enabled())
        return;
    const auto listener = platform::audio_listener_state();
    if (listener == platform::AudioListenerState::failed) {
        (void)stream_control(false);
        return;
    }
    if (listener != platform::AudioListenerState::listening)
        return;
    if (!server) {
        const auto stream = platform::audio_listener_stream();
        if (stream.state(stream.context) != TcpStreamState::connected)
            return;
        // The client state exists only while a client is connected, in PSRAM when there is some.
        server = platform::new_large<Server>();
        if (!server) {
            AddLog(LogLevel::error, "I2S: no memory for a stream client");
            stream.close(stream.context);
            return;
        }
        server->stream = stream;
        server->progress = platform::monotonic_milliseconds();
    }
    auto& s = *server;
    const auto connected = s.stream.state(s.stream.context);
    if (connected != TcpStreamState::connected) {
        close_server();
        return;
    }
    if (platform::monotonic_milliseconds() - s.progress >= kNetworkTimeoutMilliseconds) {
        close_server();
        return;
    }
    if (s.phase == Server::Phase::request) {
        std::array<std::uint8_t, kListenerReadBufferBytes> input{};
        const auto received = s.stream.read(s.stream.context, input.data(), input.size());
        if (received.state == TcpStreamIoState::would_block)
            return;
        if (received.state != TcpStreamIoState::progressed) {
            close_server();
            return;
        }
        s.progress = platform::monotonic_milliseconds();
        for (std::size_t i = 0; i < received.size; ++i) {
            if (s.request_size == s.request.size()) {
                close_server();
                return;
            }
            s.request[s.request_size++] = static_cast<char>(input[i]);
            if (s.request_size >= kHttpHeaderTerminator.size() &&
                std::memcmp(s.request.data() + s.request_size - kHttpHeaderTerminator.size(),
                    kHttpHeaderTerminator.data(), kHttpHeaderTerminator.size()) == 0) {
                serve_request();
                return;
            }
        }
    } else if (s.phase == Server::Phase::response) {
        if (!send_response())
            close_server();
    } else if (s.phase == Server::Phase::streaming) {
        const auto session = status(s.session);
        if (session.state == State::failed || !s.attached) {
            close_server();
            return;
        }
        if (session.state == State::ended) {
            // Capture is normally indefinite; native finish requests produce a terminal chunk
            // after the last data chunk has been sent.
            constexpr std::uint8_t end[] = {'0', '\r', '\n', '\r', '\n'};
            if (!flush_chunk(s)) {
                close_server();
                return;
            }
            if (s.chunk_offset != s.chunk_size)
                return;
            const auto sent =
                s.stream.write(s.stream.context, end + s.end_offset, sizeof(end) - s.end_offset);
            if (sent.state == TcpStreamIoState::progressed)
                s.end_offset += sent.size;
            else if (sent.state != TcpStreamIoState::would_block) {
                close_server();
                return;
            }
            if (s.end_offset == sizeof(end)) {
                s.phase = Server::Phase::closing;
                s.progress = platform::monotonic_milliseconds();
            }
        }
    } else if (s.phase == Server::Phase::closing && platform::audio_listener_idle())
        close_server();
}
} // namespace newmota::audio
