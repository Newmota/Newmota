/*
  cxx_nothrow_new.cpp - Allocation that returns nullptr on failure

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file cxx_nothrow_new.cpp
 * @brief Nothrow `operator new` for toolchains whose libstdc++ version aborts.
 *
 * libstdc++ calls the throwing form and catches its exception. Without exceptions the
 * throwing form aborts on allocation failure, so the caller never sees nullptr. These
 * allocate directly. The matching `operator delete` of libstdc++ calls free().
 */

#include <cstdlib>
#include <new>

void* operator new(const std::size_t size, const std::nothrow_t&) noexcept {
    return std::malloc(size ? size : 1U);
}

void* operator new[](const std::size_t size, const std::nothrow_t&) noexcept {
    return std::malloc(size ? size : 1U);
}
