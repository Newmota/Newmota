/*
  matter_node.h - clock and certificate access for the root node of a Matter camera

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file matter_node.h
 * @brief Native part of Time Synchronization and TLS Certificate Management in the matter module.
 */

#pragma once

struct bvm;

namespace newmota {

class TimeService;

/** @brief Gives the clusters the shared clock; lives as long as the application. */
void matter_node_bind_time(TimeService* time);

/** @brief matter.time() gives [UTC as epoch-us or nil, source]; 0 none, 1 manual, 2 NTP, 3 RTC,
 * 4 GPS, 5 a Matter controller. An epoch-us is 8 little-endian bytes. */
int matter_time(bvm* vm);
/** @brief matter.time_set(us) is false while NTP, GPS or the Time command set the clock. */
int matter_time_set(bvm* vm);
/** @brief matter.time_shift(us, seconds) moves an epoch-us by a signed number of seconds. */
int matter_time_shift(bvm* vm);
/** @brief matter.zone() gives [held, standard offset, current offset] in seconds; the offsets are
 * the timezone settings' own unless zone_hold() replaced them. */
int matter_zone(bvm* vm);
/** @brief matter.zone_hold(seconds or nil, daylight) puts the clock's offset under Matter until
 * a timezone command; nil leaves the settings in effect. */
int matter_zone_hold(bvm* vm);
/** @brief matter.zone_release() returns the offset to the timezone settings. */
int matter_zone_release(bvm* vm);
/** @brief matter.ntp_server(text or nil) sets the server tried after NtpServer1 to 3; false for
 * text that is neither a domain name nor an IP address. */
int matter_ntp_server(bvm* vm);
/** @brief matter.x509_key(der) gives the uncompressed P-256 point of a certificate, empty bytes
 * for another key type, or nil when it is no certificate or not valid now. */
int matter_x509_key(bvm* vm);

} // namespace newmota
