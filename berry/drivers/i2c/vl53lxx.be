# ST VL53L0X and VL53L1X laser distance sensors on I2C.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later AND BSD-3-Clause AND MIT
#
# ST publishes no register description. The register settings and sequences come from ST's API as in
# https://github.com/stm32duino/VL53L0X and https://github.com/stm32duino/VL53L1X (BSD-3-Clause),
# and the short form of the VL53L0X start from https://github.com/pololu/vl53l0x-arduino (MIT):
#
#   Copyright (c) 2016-2018 STMicroelectronics. All rights reserved.
#
#   Redistribution and use in source and binary forms, with or without modification, are permitted
#   provided that the following conditions are met:
#   1. Redistributions of source code must retain the above copyright notice, this list of
#      conditions and the following disclaimer.
#   2. Redistributions in binary form must reproduce the above copyright notice, this list of
#      conditions and the following disclaimer in the documentation and/or other materials provided
#      with the distribution.
#   3. Neither the name of STMicroelectronics nor the names of its contributors may be used to
#      endorse or promote products derived from this software without specific prior written
#      permission.
#
#   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR
#   IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY,
#   FITNESS FOR A PARTICULAR PURPOSE, AND NON-INFRINGEMENT OF INTELLECTUAL PROPERTY RIGHTS ARE
#   DISCLAIMED. IN NO EVENT SHALL STMICROELECTRONICS INTERNATIONAL N.V., THE COPYRIGHT HOLDER OR
#   CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
#   CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
#   SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
#   THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
#   OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
#   POSSIBILITY OF SUCH DAMAGE.
#
#   Copyright (c) 2017-2022 Pololu Corporation.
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
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Vl53l0x())          # or Vl53l1x()
# Several sensors, each with its XSHUT line on a GPIO and a free address:
#               Vl53.hold([4, 5])
#               newmota.add_driver(Vl53l0x(0x30, "VL53L0X-1", 4))
#               newmota.add_driver(Vl53l0x(0x31, "VL53L0X-2", 5))
# Vl53l0x(addr, name, pin) and Vl53l1x(addr, name, pin); address 0x29, which every sensor has after
# power-on. With a pin the driver resets the sensor and gives it the address. The pin only pulls
# low, needs USE_BERRY_GPIO, and the module needs its own pull-up.
#
# SENSOR: "VL53L0X" or "VL53L1X" with Distance in m, every 250 ms; Tasmota shows cm. The VL53L0X
# gives the median of five values, as in Tasmota, up to 2.2 m; the VL53L1X up to 4 m. There is no
# value when the sensor marks a measurement as invalid, as without an object in reach.
#
# Identified by the model number. The TSL2561, the TSL2591 and others use 0x29 as well.

#@ solidify:Vl53
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Vl53 : I2C_Sensor
  static var ADDR = 0x29

  var pin

  def init(addr, name, pin)
    self.pin = pin
    if addr == nil addr = self.ADDR end
    if pin != nil self.place(addr) end
    super(self).init(addr, name)
  end

  def fields(sensor) return {"Distance": sensor.DISTANCE} end

  # Keeps the sensors on these pins in reset, so that each can get its address alone.
  static def hold(pins)
    import gpio
    for pin : pins
      gpio.pin_mode(pin, gpio.OUTPUT)
      gpio.digital_write(pin, 0)
    end
  end

  # Resets the sensor, which returns to ADDR, and moves it to its address.
  def place(addr)
    import gpio
    self.hold([self.pin])
    self.pause(1)
    gpio.pin_mode(self.pin, gpio.INPUT)
    self.pause(2)
    self.addr = self.ADDR
    if self.wire == nil self.wire = newmota.wire_scan(self.addr) end
    if addr != self.addr && self.wire != nil && self.known() self.move(addr) end
    self.addr = addr
  end

  def identify()
    # A sensor that lost its power is back at ADDR.
    if self.sensor != nil && self.pin != nil && !self.wire.detect(self.addr)
      self.place(self.addr)
    end
    return self.known()
  end

  def show(distance)
    self.values["Distance"] = distance != nil ? distance / 1000.0 : nil
    self.publish()
  end

  def stop() end

  # Berry calls deinit() again when it frees the instance. Another one may use the sensor by then.
  def deinit()
    if self.sensor == nil || self.wire == nil return end
    self.stop()
    if self.pin != nil self.hold([self.pin]) end
    self.wire = nil
    super(self).deinit()
  end
end

#@ solidify:Vl53l0x
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Vl53l0x : Vl53
  static var NAME = "VL53L0X"
  # Pairs of register and value; register 0xFF selects the bank.
  static var TUNING = bytes(
    "FF010000FF00090010001100240125FF7500FF014E2C48003020FF00300954003104320340834625"
    "6000270050065100529656085730610062006400650066A0FF012232471449FF4A00FF007A0A7B00"
    "7821FF012334420044FF4526460540400E06201A4340FF0034033544FF0131044B094C054D04FF00"
    "440045204708482867007004710172FE76007700FF010D01FF00800101F8FF018E010001FF008000")

  var secret        # content of register 0x91, written back before each measurement
  var last          # five distances in mm, 9999 for none

  def table(pairs)
    var at = 0
    while at < pairs.size()
      if !self.write8(pairs[at], pairs[at + 1]) return false end
      at += 2
    end
    return true
  end

  def known()
    # A failed transfer may have left another bank selected.
    if self.sensor != nil self.write8(0xFF, 0x00) end
    return self.wire.read(self.addr, 0xC0, 2) == 0xEEAA
  end

  def move(addr) self.write8(0x8A, addr) end

  # Sets and clears bits of a register.
  def change(reg, set, clear)
    var value = self.wire.read(self.addr, reg, 1)
    return value != nil && self.write8(reg, (value | set) & ~clear)
  end

  def setup()
    self.last = nil
    if !self.change(0x89, 0x01, 0) ||                       # I2C lines at 2.8 V
        !self.table(bytes("88008001FF010000")) return nil end
    self.secret = self.wire.read(self.addr, 0x91, 1)
    # Ask for the factory setting of the reference detectors.
    if self.secret == nil || !self.table(bytes("0001FF0080008001FF010000FF06")) ||
        !self.change(0x83, 0x04, 0) || !self.table(bytes("FF0781018001946B8300")) return nil end
    return 50
  end

  # Selects as many of the good reference detectors as the factory did, and loads the settings.
  def configure()
    var wire = self.wire
    var count = wire.read(self.addr, 0x83, 1)
    if count == nil || count == 0 || !self.write8(0x83, 0x01) return false end
    count = wire.read(self.addr, 0x92, 1)
    if count == nil || !self.table(bytes("8100FF06")) || !self.change(0x83, 0, 0x04) ||
        !self.table(bytes("FF010001FF008000")) return false end
    var good = wire.read_bytes(self.addr, 0xB0, 6)
    if good == nil || good.size() != 6 return false end
    var first = count & 0x80 ? 12 : 0
    count &= 0x7F
    for i : 0 .. 47
      var mask = 1 << (i & 7)
      if i < first || count == 0
        good[i >> 3] = good[i >> 3] & ~mask
      elif good[i >> 3] & mask
        count -= 1
      end
    end
    # 0x71 and 0x72 end the setup: the time for a measurement stays 34 ms without two of its steps.
    return self.table(bytes("FF014F004E2CFF00B6B4")) && wire.write_bytes(self.addr, 0xB0, good) &&
      self.table(self.TUNING) && self.table(bytes("0A04")) && self.change(0x84, 0, 0x10) &&
      self.table(bytes("0B0171027290"))
  end

  def start()
    return self.table(bytes("8001FF010000")) && self.write8(0x91, self.secret) &&
      self.table(bytes("0001FF0080000001"))
  end

  # Steps: 0 settings, 1 and 2 the two calibrations, 3 measurements.
  def measure()
    if self.phase == 0
      self.phase = 1
      return self.configure() && self.table(bytes("01010041")) ? 100 : nil
    end
    var state = self.wire.read(self.addr, 0x13, 1)
    if state == nil || state & 0x07 == 0 return nil end
    if self.phase < 3
      self.phase += 1
      if !self.table(bytes("0B010000")) return nil end
      if self.phase == 2 return self.table(bytes("01020001")) ? 100 : nil end
      return self.write8(0x01, 0xE8) && self.start() ? 100 : nil
    end
    state = self.wire.read(self.addr, 0x14, 1)
    var distance = self.wire.read(self.addr, 0x1E, 2)
    if state == nil || distance == nil || !self.write8(0x0B, 0x01) || !self.start() return nil end
    if (state >> 3) & 0x0F != 11 || distance == 0 || distance > 2200 distance = 9999 end
    self.show(self.median(distance))
    return 100
  end

  def median(distance)
    if self.last == nil
      self.last = [distance, distance, distance, distance, distance]
    end
    self.last.remove(0)
    self.last.push(distance)
    for middle : self.last
      var below = 0
      var above = 0
      for other : self.last
        if other < middle below += 1 elif other > middle above += 1 end
      end
      if below < 3 && above < 3 return middle != 9999 ? middle : nil end
    end
  end
end

#@ solidify:Vl53l1x
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Vl53l1x : Vl53
  static var NAME = "VL53L1X"
  # Registers 0x2D to 0x87 after the low byte of the first: long distance, 100 ms per measurement.
  static var CONFIG = bytes(
    "2D0000000102000208000810010100000000FF000F0000000000200B0000020A2100000500000000"
    "C8000038FF010008000001CC0F01F10D0168008008B8000000000F8900000000000000010F0D0E0E"
    "000002C7FF9B000000010000")

  var period        # what the register for the time between two measurements holds
  var missing       # looks in a row without a new measurement

  # Register numbers have 16 bits.
  def get(reg, count)
    self.wire._begin_transmission(self.addr)
    self.wire._write(reg >> 8)
    self.wire._write(reg & 0xFF)
    self.wire._end_transmission(false)
    return self.receive(count)
  end

  def put(reg, value)
    self.wire._begin_transmission(self.addr)
    self.wire._write(reg >> 8)
    self.wire._write(reg & 0xFF)
    self.wire._write(value & 0xFF)
    return self.wire._end_transmission() == 0
  end

  # The question for the model would write to a register of a VL53L0X, so that is ruled out first.
  def known()
    return self.wire.read(self.addr, 0xC0, 1) != 0xEE && self.get(0x010F, 2) == 0xEACC
  end

  def move(addr) self.put(0x0001, addr) end

  def setup()
    self.missing = 0
    var state = self.get(0x00E5, 1)
    if state == nil || state & 0x01 == 0 return nil end      # still starting
    # One measurement calibrates the sensor.
    return self.wire.write_bytes(self.addr, 0x00, self.CONFIG) && self.put(0x0087, 0x40) ? 200 : nil
  end

  def measure()
    var state = self.get(0x0031, 1)
    if state == nil return nil end
    if state & 0x01 == 0
      self.missing += 1
      return self.missing < 4 ? 100 : nil
    end
    self.missing = 0
    if self.phase == 0
      self.phase = 1
      var clock = self.get(0x00DE, 2)
      if clock == nil || clock & 0x3FF == 0 return nil end
      self.period = (clock & 0x3FF) * 215                    # 200 ms with ST's factor 1.075
      return self.put(0x0086, 0x01) && self.put(0x0087, 0x00) && self.put(0x0008, 0x09) &&
        self.put(0x000B, 0x00) && self.put(0x006C, self.period >> 24) &&
        self.put(0x006D, self.period >> 16) && self.put(0x006E, self.period >> 8) &&
        self.put(0x006F, self.period) && self.put(0x0087, 0x40) ? 200 : nil
    end
    # Something else after a reset.
    if self.get(0x006C, 4) != self.period return nil end
    state = self.get(0x0089, 1)
    var distance = self.get(0x0096, 2)
    if state == nil || distance == nil || !self.put(0x0086, 0x01) return nil end
    self.show(state & 0x1F == 9 && distance > 0 && distance <= 4000 ? distance : nil)
    return 100
  end

  def stop() self.put(0x0087, 0x00) end                      # laser off
end
