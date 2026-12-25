# NXP MFRC522 reader (RC522 module) for 13.56 MHz tags (ISO 14443 type A, MIFARE, NTAG) on hardware
# SPI, written from NXP's data sheets MFRC522 and MF1S50YYX_V1; output as Tasmota's
# xsns_80_mfrc522.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The module's SDA is the CS: an Output Hi pin or a free one with a pull-up. MISO, MOSI and SCK go to
# SPI MISO, SPI MOSI and SPI CLK, RST to 3.3 V; IRQ stays open. Supply and signals 3.3 V. Not on
# BK7231N, BK7238 and BK7252, which have no SPI here. Not tested on hardware.
#
# Needs serial_driver.be and serial_reader.be from the serial folder first; USE_MQTT.
# app.be:       var rfid = Mfrc522(CS_PIN)
#               newmota.add_driver(rfid)
#               rfid.on_read = def (tag) print("tag", tag["UID"]) end          # optional
# Mfrc522(cs, bus, name); bus is 1 and name "RC522" without one.
#
# Every tag is published as Tasmota does, tele/<topic>/SENSOR {"RC522":{"UID":"04A1B2C3"}}; the UID
# has 4, 7 or 10 bytes. A tag that stays there counts once; the search goes on after 2 s.
#
#   rfid.show_type = true      adds "Type", the kind of tag, as a Tasmota build with
#                              USE_RC522_TYPE_INFORMATION
#   rfid.show_data = true      adds "Data" for MIFARE Classic, the letters and digits at the start of
#                              block 1, read with key A FFFFFFFFFFFF, as with USE_RC522_DATA_FUNCTION.
#                              A tag with another key counts again every 2 s.
#   rfid.set_gain(7)           antenna gain 0 to 7, 4 without it: Tasmota's Sensor80 1 <gain>
#
# A UID is no proof of identity: it can be copied.
#
# The loop waits while the reader searches, about 2 ms every 250 ms, and once for a new tag, 5 to
# 20 ms (calculated). The driver sets up a reader that was reset or lost its field by itself.
#
# From other sources: 0x3D in ModeReg, the frames REQA, SELECT and HLTA from ISO 14443-3 as NXP's
# MF1S50YYX_V1 shows them, the kinds of tag from NXP's AN10833.

#@ solidify:Mfrc522
#@ requires:USE_BERRY_SPI,USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Mfrc522 : Serial_Reader
  static var NAME = "RC522"
  # Register and value: a timer with steps of 25 us that starts after each transmission, 100 % ASK,
  # no bits behind a collision, and the antenna.
  static var SETUP = bytes("2A802BA91540113D0E001483")
  static var TYPES = {0x00: "MIFARE Ultralight or Ultralight C", 0x01: "MIFARE TNP3XXX",
    0x08: "MIFARE 1KB", 0x09: "MIFARE Mini, 320 bytes", 0x10: "MIFARE Plus", 0x11: "MIFARE Plus",
    0x18: "MIFARE 4KB", 0x20: "PICC compliant with ISO/IEC 14443-4",
    0x40: "PICC compliant with ISO/IEC 18092 (NFC)"}

  var show_type, show_data
  var gain
  var step          # 0 reset the reader, 1 set it up, 2 search
  var pause         # ticks until the next search
  var sak           # last answer to SELECT
  var tx, rx        # one register

  def init(cs, bus, name)
    import spi
    self.name = name != nil ? name : self.NAME
    self.gain = 4
    self.step = 0
    self.pause = 0
    self.tx = bytes(-2)
    self.rx = bytes(-2)
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "hz": 4000000})
  end

  # The first byte has the address above bit 0, and bit 7 set to read.
  def put(reg, value)
    self.tx[0] = reg << 1
    self.tx[1] = value
    self.port.write(self.tx)
  end

  def get(reg)
    self.tx[0] = 0x80 | reg << 1
    self.tx[1] = 0
    self.port.transfer(self.tx, self.rx)
    return self.rx[1]
  end

  def set_gain(value)
    self.gain = value & 7
    self.step = 0
  end

  def every_250ms()
    if self.pause > 0
      self.pause -= 1
      return
    end
    try
      # Both transmitters on and no encryption left over; without a reader one of them is wrong.
      if self.step == 2 && (self.get(0x14) & 3 != 3 || self.get(0x08) & 8 != 0) self.step = 0 end
      if self.step == 0
        self.put(0x01, 0x0F)
        self.step = 1
      elif self.step == 1
        for i : 0 .. self.SETUP.size() / 2 - 1
          self.put(self.SETUP[2 * i], self.SETUP[2 * i + 1])
        end
        self.put(0x26, self.gain << 4 | 0x08)
        self.step = 2
      else
        self.search()
      end
    except "io_error"
      self.step = 0
    end
  end

  # Sends a command to the tag and returns the answer, or nil. framing is the value of BitFramingReg;
  # time is how long the tag may take to start its answer, in units of 25 us.
  def exchange(data, framing, crc, time, command)
    self.put(0x01, 0)
    self.put(0x12, crc)
    self.put(0x13, crc)
    self.put(0x2C, time >> 8)
    self.put(0x2D, time & 0xFF)
    self.put(0x0A, 0x80)                    # empties the FIFO
    self.put(0x04, 0x7F)                    # clears the interrupt bits
    self.put(0x0D, framing)
    self.port.write(bytes("12"), data)
    self.put(0x01, command)
    if command == 0x0C self.put(0x0D, 0x80 | framing) end
    var until = newmota.millis(30)          # only for a reader that fell silent
    var state
    while true
      state = self.get(0x04)
      if state & 0x31 != 0 break end        # received, command done or time over
      if newmota.time_reached(until) return nil end
    end
    if command != 0x0C || state & 0x20 == 0 return nil end
    var count = self.get(0x0A) & 0x7F
    var ask = bytes(count + 1)
    for i : 1 .. count ask.add(0x92, 1) end
    ask.add(0, 1)
    return self.port.transfer(ask)[1 .. count]
  end

  # As exchange() for whole bytes with a checksum; nil also for a wrong answer.
  def ask(data, time)
    var answer = self.exchange(data, 0, 0x80, time, 0x0C)
    return answer != nil && self.get(0x06) & 0x1F == 0 ? answer : nil
  end

  def search()
    var answer = self.exchange(bytes("26"), 7, 0, 40, 0x0C)            # REQA has 7 bits
    if answer == nil || answer.size() == 0 return end
    var uid = bytes()
    for level : [0x93, 0x95, 0x97]
      var part = self.select(level)
      if part == nil return end
      if self.sak & 4 == 0
        uid .. part
        self.report(uid)
        self.pause = 7
        return
      end
      uid .. part[1 .. 3]                   # behind the cascade tag 88
    end
  end

  # Finds the 4 bytes of one level of the UID and selects the tag that has them. When several tags
  # answer, the one with a 1 at the first different bit is taken.
  def select(level)
    var data = bytes("0020000000000000")
    data[0] = level
    var known = 0                           # bits
    while true
      var at = 2 + known / 8
      var bits = known % 8
      data[1] = at << 4 | bits
      var answer = self.exchange(data[0 .. at - (bits != 0 ? 0 : 1)], bits << 4 | bits, 0, 40, 0x0C)
      if answer == nil || answer.size() == 0 return nil end
      var error = self.get(0x06) & 0x1F
      var mask = (1 << bits) - 1
      answer[0] = data[at] & mask | answer[0] & ~mask & 0xFF
      for i : 0 .. answer.size() - 1
        if at + i < 7 data[at + i] = answer[i] end
      end
      if error == 0 break end
      var collision = self.get(0x0E)
      if error != 8 || collision & 0x20 != 0 return nil end
      collision = collision & 0x1F != 0 ? collision & 0x1F : 32
      if collision <= known collision += known - bits end
      if collision <= known || collision > 32 return nil end
      known = collision
      at = 2 + (known - 1) / 8
      data[at] = data[at] | 1 << (known - 1) % 8
    end
    if data[2] ^ data[3] ^ data[4] ^ data[5] != data[6] return nil end
    data[1] = 0x70
    var sak = self.ask(data[0 .. 6], 40)
    if sak == nil || sak.size() == 0 return nil end
    self.sak = sak[0]
    return data[2 .. 5]
  end

  def report(uid)
    var kind = self.sak & 0x7F
    var tag = {"UID": uid.tohex()}
    if self.show_data && (kind == 0x08 || kind == 0x09 || kind == 0x18)
      var data = self.read_block(1, uid)
      if data != nil tag["Data"] = data end
    end
    if self.show_type tag["Type"] = self.TYPES.find(kind, "Unknown type") end
    self.ask(bytes("5000"), 40)             # HLTA: the tag is silent now until it is taken away
    self.put(0x08, 0)                       # ends the encryption
    self.event(tag)
  end

  # Text at the start of a block, or nil.
  def read_block(block, uid)
    var data = bytes("6000FFFFFFFFFFFF")
    data[1] = block
    self.exchange(data .. uid[uid.size() - 4 .. uid.size() - 1], 0, 0, 80, 0x0E)
    if self.get(0x08) & 8 == 0 return nil end
    var answer = self.ask(bytes("30").add(block, 1), 200)
    if answer == nil || answer.size() < 16 return nil end
    var count = 0
    while count < 16
      var char = answer[count]
      if (char < 0x30 || char > 0x39) && (char | 0x20 < 0x61 || char | 0x20 > 0x7A) break end
      count += 1
    end
    answer.resize(count)
    return answer.asstring()
  end
end
