/*
  sys.h - host stand-in for the lwIP header of the WebRTC test

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#pragma once

#include <pthread.h>

typedef pthread_mutex_t sys_mutex_t;

#define ERR_OK 0
#define sys_mutex_new(mutex) pthread_mutex_init(mutex, 0)
#define sys_mutex_free(mutex) (void)pthread_mutex_destroy(mutex)
#define sys_mutex_lock(mutex) (void)pthread_mutex_lock(mutex)
#define sys_mutex_unlock(mutex) (void)pthread_mutex_unlock(mutex)
