# NXP PN532 reader for 13.56 MHz tags (ISO 14443 type A, MIFARE, NTAG) on its HSU port.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The module's TXD goes to rx, its RXD to tx, and its switches select HSU. Supply and signals 3.3 V.
# Not tested on hardware.
#
# Needs serial_driver.be and serial_reader.be first; USE_MQTT.
# app.be:       var nfc = Pn532(RX_PIN, TX_PIN)
#               newmota.add_driver(nfc)
#               nfc.on_read = def (tag) print("tag", tag["UID"]) end           # optional
#
# Every tag is published as Tasmota does, tele/<topic>/SENSOR {"PN532":{"UID":"04A1B2C3"}}. A tag
# that stays there counts again after 2 s. The driver only reads the UID; it does not read or write
# the tag's memory.
#
# Frames and commands follow NXP's PN532 user manual UM0701-02.

#@ solidify:Pn532
#@ requires:USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Pn532 : Serial_Reader
  static var NAME = "PN532"

  var ready         # true when the reader has answered the last command
  var missed        # ticks without an answer
  var pause         # ticks until the next search

  def init(rx, tx, name)
    self.pause = 0
    super(self).init(rx, tx, 115200, name)
    self.start()
  end

  # Wakes the reader and selects normal mode; the rest follows its answers.
  def start()
    self.port.write(bytes("5555000000"))
    self.send(bytes("D414011400"))
  end

  # data: D4, command and its values.
  def send(data)
    var frame = bytes("0000FF")
    frame.add(data.size(), 1)
    frame.add(-data.size() & 0xFF, 1)
    frame .. data
    frame.add(-self.sum(data, 0, data.size()) & 0xFF, 1)
    frame.add(0, 1)
    self.port.write(frame)
    self.ready = false
    self.missed = 0
  end

  def every_250ms()
    self.poll()
    if !self.ready
      self.missed += 1
      if self.missed > 4 self.start() end
    elif self.pause > 0
      self.pause -= 1
    else
      self.send(bytes("D44A0100"))         # search one type A tag
    end
  end

  # 00 00 FF, length, its complement, data, checksum, 00; the acknowledgement has length 0.
  def frame_size(buf, at)
    if buf[at] != 0 return 0 end
    if at + 5 > buf.size() return 5 end
    if buf[at + 1] != 0 || buf[at + 2] != 0xFF return 0 end
    var length = buf[at + 3]
    if length == 0 return buf[at + 4] == 0xFF ? 6 : 0 end
    return (length + buf[at + 4]) & 0xFF ? 0 : length + 7
  end

  def frame(buf, at, count)
    if count == 6 return buf[at + 5] == 0 end
    if (self.sum(buf, at + 5, count - 6) & 0xFF) != 0 return false end
    var answer = buf.get(at + 5, -2)
    if answer == 0xD515
      self.send(bytes("D43205FF0102"))     # give up a search after three tries, a few ms each
    elif answer == 0xD533
      self.ready = true
    elif answer == 0xD54B
      self.ready = true
      if buf[at + 7] == 1
        self.pause = 8
        self.event({"UID": buf[at + 13 .. at + 12 + buf[at + 12]].tohex()})
      end
    end
    return true
  end
end
