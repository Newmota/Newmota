/*
  camera_webrtc.h - WebRTC live video of the cameras for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_webrtc.h
 * @brief One WebRTC viewer of the H.264 stream, for the CSI cameras and for the BK7258.
 *
 * The camera's owner starts and stops it. Offers come from the port-81 page or from Matter; video
 * from the encoder's task and audio from the audio worker.
 */
#pragma once
#include "newmota/platform/camera_h264.h"

#include <cstddef>
#include <cstdint>

namespace newmota::platform::camera_webrtc {

/** @brief Payload type and RTP clock step of the audio track. */
struct AudioCodec final {
    std::uint8_t payload_type;
    std::uint16_t samples_per_packet; ///< RTP timestamp step per 20 ms packet
};

/**
 * @brief Makes a new DTLS key and opens the DTLS and STUN socket on UDP 5005 with its tasks;
 * application task.
 */
[[nodiscard]] bool start();

/** @brief Ends the tasks and the session. End web server and audio worker before it. */
void stop();

/** @brief Reports whether start() has opened a session. */
[[nodiscard]] bool active();

/**
 * @brief Answers an SDP offer from the port-81 endpoint or a Matter controller.
 *
 * It takes the first video section with H.264 and the first audio section with the audio codec, and
 * rejects every other one. A valid offer ends the session before it.
 * @param local_ip IPv4 address of the interface the offer arrived on, network order; 0 takes
 *        the default interface's, for an offer that came over Matter.
 * @param id Receives the number of the new session, if not null.
 * @return The answer length, or 0 when the camera is not in a WebRTC session, the offer takes
 *         neither track or has no SHA-256 fingerprint, or the answer does not fit.
 */
[[nodiscard]] std::size_t answer(const char* offer, std::size_t offer_size, std::uint32_t local_ip,
    char* answer, std::size_t capacity, std::uint32_t* id = nullptr);

/**
 * @brief Makes an SDP offer for a Matter controller, with setup:actpass.
 * @param local_ip As for answer().
 * @param id Receives the number of the new session.
 * @return The offer length, or 0 outside a WebRTC session.
 */
[[nodiscard]] std::size_t offer(
    std::uint32_t local_ip, char* offer, std::size_t capacity, std::uint32_t& id);

/**
 * @brief Takes the answer to the last offer.
 * @return false without a pending offer, or for an answer that takes neither track, has no SHA-256
 *         fingerprint or wants this side as the DTLS client.
 */
[[nodiscard]] bool accept_answer(const char* answer, std::size_t answer_size);

/** @brief Returns the number of the session that answer() or offer() began last; 0 without one. */
[[nodiscard]] std::uint32_t session();

/** @brief Ends the session with this number and its media; without effect on a newer one. */
void end_session(std::uint32_t id);

/**
 * @brief Reports whether a viewer takes media: DTLS is done and its STUN requests still arrive.
 *
 * Without a request for 30 s its consent has ended (RFC 7675); media goes on when one arrives.
 */
[[nodiscard]] bool streaming();

/** @brief Reports whether the viewer takes sound as well; some offers have no audio section. */
[[nodiscard]] bool streaming_audio();

/**
 * @brief Sends one access unit; a new viewer gets nothing before the first keyframe.
 * @param rtp_time Time of the picture on the 90 kHz clock, from any start.
 */
void send_video(const camera_h264::Encoded& frame, std::uint32_t rtp_time);

/** @brief Returns the audio codec the SDP announces. */
[[nodiscard]] AudioCodec audio_codec();

/**
 * @brief Sends one encoded 20 ms audio packet; safe from an audio worker task.
 * @return false while nobody takes sound.
 */
bool send_audio(const std::uint8_t* payload, std::size_t size);

/** @brief What the chip adds; camera_webrtc.cpp calls it. */
namespace port {
/** @brief Allocates zeroed memory for the session, whose keys every packet reads. */
[[nodiscard]] void* allocate(std::size_t size);
void release(void* memory);
/** @brief Starts a task that runs @p receive, and the video sender if the encoder has none. */
[[nodiscard]] bool start_tasks(void (*receive)());
/** @brief Waits until these tasks have ended; @p receive returns within a socket timeout. */
void join_tasks();
} // namespace port

} // namespace newmota::platform::camera_webrtc
