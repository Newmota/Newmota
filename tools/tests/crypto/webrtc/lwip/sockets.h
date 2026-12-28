/*
  sockets.h - host stand-in for the lwIP header of the WebRTC test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define lwip_socket socket
#define lwip_bind bind
#define lwip_setsockopt setsockopt
#define lwip_sendto sendto
#define lwip_recvfrom recvfrom
#define lwip_close close
#define inet_ntoa_r(address, text, size) inet_ntop(AF_INET, &(address), text, size)
