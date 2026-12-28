/*
  netif.h - host stand-in for the lwIP header of the WebRTC test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <netinet/in.h>

// The default interface has 127.0.0.1.
#define netif_default "lo"
#define netif_ip4_addr(interface) (interface)
#define ip4_addr_get_u32(address) ((void)(address), htonl(INADDR_LOOPBACK))
