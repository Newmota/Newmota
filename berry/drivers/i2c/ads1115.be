# TI ADS1115 converter with four analog inputs on I2C, written from TI's data sheet SBAS444E.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Not tested on hardware.
#
# Needs i2c_driver.be first.
# autoexec.be:  load("i2c_driver.be")  load("ads1115.be")  load("app.be")
# app.be:       newmota.add_driver(Ads1115())               # address 0x48
#               newmota.add_driver(Ads1115(0x49, "ADS1115-49", 1))
#
# Ads1115(addr, name, scale, differential); nil or a missing value takes the default.
#   scale         full scale, as in Tasmota's Sensor12: 0 6.144 V, 1 4.096 V, 2 2.048 V,
#                 3 1.024 V (default), 4 0.512 V, 5 0.256 V. An input never takes more than VDD.
#   differential  true measures AIN0 against AIN1 as A0 and AIN2 against AIN3 as A1.
#
# SENSOR shows Tasmota's fields A0 to A3 with the converter's counts, -32768 to 32767 for the
# full scale. Each input is measured once a second, in differential mode twice.

#@ solidify:Ads1115
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ads1115 : I2C_Driver
  static var FIELDS = ["A0", "A1", "A2", "A3"]
  static var CONVERSION = 0      # registers
  static var CONFIG = 1

  var sensor, values
  var inputs        # multiplexer setting of each field
  var setup         # configuration without the multiplexer setting
  var at            # field being measured
  var config        # configuration of the running conversion
  var busy          # ticks that found it unfinished

  def init(addr, name, scale, differential)
    super(self).init("ADS1115", addr != nil ? addr : 0x48)
    if self.wire == nil return end
    import sensor
    self.inputs = differential ? [0, 3] : [4, 5, 6, 7]
    # Start one conversion, 16 per second, comparator off.
    self.setup = 0x8123 | ((scale != nil ? scale : 3) << 9)
    self.values = {}
    var fields = {}
    for i : 0 .. self.inputs.size() - 1
      fields[self.FIELDS[i]] = sensor.COUNT
    end
    self.sensor = sensor.add(name != nil ? name : "ADS1115", fields)
    self.at = 0
    self.start()
  end

  def start()
    self.config = self.setup | (self.inputs[self.at] << 12)
    self.busy = 0
    self.wire.write(self.addr, self.CONFIG, self.config, 2)
  end

  def every_250ms()
    if self.wire == nil return end
    # A conversion takes 69 ms at most. Its highest bit reads 0 until then, and the other bits
    # differ after a reset of the chip, whose result register then holds a false 0.
    var state = self.wire.read(self.addr, self.CONFIG, 2)
    if state == self.config & 0x7FFF && self.busy < 4
      self.busy += 1
      return
    end
    var value = state == self.config ? self.wire.read(self.addr, self.CONVERSION, 2) : nil
    if value != nil value = (value ^ 0x8000) - 0x8000 end      # two's complement
    self.values[self.FIELDS[self.at]] = value
    self.at += 1
    if self.at == self.inputs.size()
      self.at = 0
      self.sensor.set(self.values)
    end
    self.start()
  end

  def deinit()
    if self.sensor != nil self.sensor.remove() end
  end
end
