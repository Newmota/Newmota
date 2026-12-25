# Serial_Driver: base class for Berry drivers of devices that send frames over a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# class MyDevice : Serial_Driver
#   def init(rx, tx) super(self).init(rx, tx, 9600) end
#   def every_second() self.poll() end
#   # Size of the frame that starts at buf[at], also when its end is still missing; 0 for none.
#   def frame_size(buf, at) return buf[at] == 0xAA ? 10 : 0 end
#   # Uses the frame and returns true, or false when its checksum is wrong.
#   def frame(buf, at, count) return true end
# end
#
# Pins: any free ones on ESP; other chips have fixed routes, and BK7231N and BK7238 open one port at
# a time, on GPIO1 and 0 or GPIO10 and 11 (RX, TX).
#
# poll() never waits: a frame that arrives in pieces stays in `buf` until it is whole. After a
# wrong frame the search goes on one byte later, so a good frame behind lost bytes is not missed.

#@ solidify:Serial_Driver
#@ requires:USE_SERIAL

class Serial_Driver
  var port          # serial port
  var buf           # received bytes that are not yet a whole frame

  # tx may be nil for a device that only sends.
  def init(rx, tx, baud)
    self.buf = bytes(64)
    self.port = serial(rx, tx != nil ? tx : -1, baud)
  end

  # Passes every whole frame received so far to frame().
  def poll()
    if self.port.available() == 0 return end
    var buf = self.buf
    buf.append(self.port.read())
    var at = 0
    while at < buf.size()
      var count = self.frame_size(buf, at)
      if at + count > buf.size() break end
      at += count > 0 && self.frame(buf, at, count) ? count : 1
    end
    buf.setbytes(0, buf, at)
    buf.resize(buf.size() - at)
  end

  # For frame_size() of a device that sends text: size of the line at buf[at] with its CR or LF.
  # 300 bytes without a line end, more than any device sends, come as a frame without one.
  def line_size(buf, at)
    for i : at .. buf.size() - 1
      if buf[i] == 0x0D || buf[i] == 0x0A return i - at + 1 end
    end
    var rest = buf.size() - at
    return rest < 300 ? rest + 1 : rest
  end

  # Sum of count bytes from buf[at] on, for checksums.
  def sum(buf, at, count)
    var total = 0
    for i : at .. at + count - 1
      total += buf[i]
    end
    return total
  end

  def deinit()
    if self.port != nil self.port.close() end
  end
end
