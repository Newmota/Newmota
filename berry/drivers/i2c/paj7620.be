# PixArt PAJ7620U2 gesture sensor on I2C, written from its data sheet, version 1.5.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later AND MIT
#
# Only the register settings in SETTINGS are third-party data: initRegisterArray of RevEng_PAJ7620
# 1.5.0, https://github.com/acrandal/RevEng_PAJ7620, under the MIT License:
#
#   Copyright (c) 2015 seeed technology inc.
#
#   Permission is hereby granted, free of charge, to any person obtaining a copy of this software
#   and associated documentation files (the "Software"), to deal in the Software without
#   restriction, including without limitation the rights to use, copy, modify, merge, publish,
#   distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
#   Software is furnished to do so, subject to the following conditions:
#
#   The above copyright notice and this permission notice shall be included in all copies or
#   substantial portions of the Software.
#
#   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
#   BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
#   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
#   DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
#   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#
# Needs i2c_driver.be, i2c_sensor.be and i2c_event.be first. Not tested on hardware.
# app.be:       var hand = Paj7620()
#               newmota.add_driver(hand)
#               hand.on_event = def (event) print(event) end      # {'Left': 1}; optional
# Paj7620(addr, name, mode); address 0x73 unless the module has another one.
#
# Everything is an event, sent to tele/<topic>/SENSOR as {"PAJ7620":{"Left":1}} and to on_event. The
# sensor has no values for the Home page. hand.mode, changed at any time, selects what is reported,
# as Sensor50 does in Tasmota:
#   0   nothing
#   1   gestures (default): Down, Up, Right, Left, Near, Far, CW and CCW, each with how often it
#       came in a row. Down, Up, Right and Left wait up to 0.7 s for a Near or Far that follows; the
#       others come within 0.2 s. A pause of 0.3 s follows, of 2.8 s after Near and Far
#   2   each change of {"Proximity":0} to 255, higher when nearer
#   3   {"Corner":1} to 4, where the hand is: 1 and 2 above, 3 and 4 below
#   5   each change of the position, {"x":5,"y":9}
# Tasmota's mode 4, a fixed PIN of corners, is left to a script. The names of the directions are
# Tasmota's; in the data sheet's table Down and Up, and Right and Left, are the other way round.
#
# The sensor is taken by its part ID.

#@ solidify:Paj7620
#@ requires:USE_I2C,USE_MQTT,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Paj7620 : I2C_Event
  static var ADDR = 0x73
  static var NAME = "PAJ7620"
  static var GESTURES = ["Down", "Up", "Right", "Left", "Near", "Far", "CW", "CCW"]
  # Pairs of register and value; register 0xEF selects the bank.
  static var SETTINGS = bytes(
    "EF00410042003707381739064201462D470F483C49004A1E4C2251105E106027"
    "8042814482048B019006950A960C97059A149C3FA519CC19CD0BCE13CF64D021"
    "EF01020F0310040225012739287F29083EFF5E3D6596679769CD6A016D2C6E01"
    "7201733574007701EF0041FF4201")

  var mode
  var pending       # number of a direction that may turn into Near or Far, or nil
  var latest        # number of the last gesture and how often it came in a row
  var row
  var seen          # last value in the modes 2 to 5
  var polls         # until the next look at the configuration

  def init(addr, name, mode)
    self.mode = mode != nil ? mode : 1
    self.row = 0
    if addr == nil addr = self.ADDR end
    # After power-on the sensor sleeps, and the first access only wakes it.
    var tries = 5
    while tries > 0 && newmota.wire_scan(addr) == nil
      self.pause(5)
      tries -= 1
    end
    super(self).init(addr, name)
  end

  def fields(sensor) return {} end

  def identify()
    var id = self.wire.read(self.addr, 0x00, -2)
    if id == 0x1E1E                      # what bank 1 has there, after a setup cut short
      self.write8(0xEF, 0x00)
      id = self.wire.read(self.addr, 0x00, -2)
    end
    return id == 0x7620
  end

  def setup()
    var at = 0
    while at < self.SETTINGS.size()
      if !self.write8(self.SETTINGS[at], self.SETTINGS[at + 1]) return nil end
      at += 2
    end
    self.pending = nil
    self.seen = 0
    self.polls = 0
    return 1000
  end

  def measure()
    if self.polls == 0
      # Another value than in SETTINGS after a reset.
      if self.wire.read(self.addr, 0x46, 1) != 0x2D return nil end
      self.polls = 10
    end
    self.polls -= 1
    if self.mode == 1 return self.gesture() end
    if self.mode == 2
      var near = self.wire.read(self.addr, 0x6C, 1)
      if near == nil return nil end
      if near != self.seen self.event({"Proximity": near}) end
      self.seen = near
    elif self.mode == 3 || self.mode == 5
      return self.position()
    end
    return 90
  end

  def position()
    var x = self.wire.read(self.addr, 0xAD, 1)
    var y = self.wire.read(self.addr, 0xAF, 1)
    if x == nil || y == nil return nil end
    if x == 0 || y == 0 return 90 end                      # no hand
    var now = x << 8 | y
    if self.mode == 3
      now = (x > 5 && x < 9) || (y > 5 && y < 9) ? 0 : (y < 9 ? 3 : 1) + (x < 9 ? 0 : 1)
    end
    if now != self.seen && now != 0
      self.event(self.mode == 3 ? {"Corner": now} : {"x": x, "y": y})
    end
    self.seen = now
    return 90
  end

  # Reading clears the flags. Two of them at once are no clear gesture.
  def gesture()
    var flags = self.wire.read(self.addr, 0x43, 1)
    if flags == nil return nil end
    var found = nil
    if flags != 0 && flags & (flags - 1) == 0
      found = 0
      while flags > 1
        flags >>= 1
        found += 1
      end
    end
    if found != nil && found < 4 && self.pending == nil
      self.pending = found
      return 500
    end
    if found == nil || found < 4 found = self.pending end
    self.pending = nil
    if found == nil return 90 end
    self.row = found == self.latest ? self.row + 1 : 1
    self.latest = found
    self.event({self.GESTURES[found]: self.row})
    return found == 4 || found == 5 ? 2800 : 300
  end
end
