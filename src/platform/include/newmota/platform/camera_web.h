/*
  camera_web.h - What every port-81 camera server sends

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/
/** @file camera_web.h
 * @brief Page, content types and limits shared by the platforms' camera::serve().
 */
#pragma once
#include "newmota_features.h"

#include <cstddef>
#include <cstdint>

namespace newmota::platform::camera::web {

// A full-sensor still takes about a second to capture, convert and encode.
inline constexpr std::uint32_t kFrameTimeoutMs = USE_CSI_STILL ? 5000 : 2000;
inline constexpr std::size_t kMaxStreams = 3;

/**
 * @brief The page of "/". The message tells an embedding page that this one has loaded.
 *
 * A refused stream reports an error and is tried again. One that ends or stalls after its first
 * picture reports nothing, so the page asks for a new one when 5 s bring no change; the noise of a
 * camera makes every picture different. A hidden page gives its place to other viewers. WebKit
 * keeps the old stream open when src changes, hence stop().
 */
inline constexpr char kIndex[] = R"html(<!doctype html><html><head>
<meta name=viewport content="width=device-width"><title>Camera</title></head>
<body style="margin:0;background:#000"><img id=i style="display:block;width:100%"><script>
const i=document.getElementById('i'),c=document.createElement('canvas');
let last,timer;
const load=()=>{clearTimeout(timer);last=0;stop();
if(!document.hidden)i.src='/stream?'+Date.now()};
i.onerror=()=>{timer=setTimeout(load,2000)};
document.onvisibilitychange=load;
setInterval(()=>{let now;
try{c.getContext('2d').drawImage(i,0,0,300,150);now=c.toDataURL()}catch{}
if(now===last)load();else last=now},5000);
load();
parent.postMessage('camera','*');
</script></body></html>)html";

inline constexpr char kStreamType[] = "multipart/x-mixed-replace;boundary=newmotaframe";
/** @brief Starts one frame of the stream; takes its size as unsigned. */
inline constexpr char kPartFormat[] =
    "--newmotaframe\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";
inline constexpr char kSnapshotDisposition[] = "inline; filename=snapshot.jpg";
inline constexpr char kNoFrame[] = "Camera not streaming";
inline constexpr char kTooManyViewers[] = "Too many viewers";

} // namespace newmota::platform::camera::web
