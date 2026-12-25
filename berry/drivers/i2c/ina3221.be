# TI INA3221 voltage and current sensor with three channels on I2C, written from TI's data sheet
# SBOS576C.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Ina3221())
#               newmota.add_driver(Ina3221(0x41, "INA3221-2", [0.1, nil, 0.05]))
# Ina3221(addr, name, shunts)
#   addr    0x40 (default) to 0x43, set with A0
#   shunts  shunt resistors of the three channels in Ω, 0.1 by default, which measures up to 1.6 A;
#           nil leaves a channel out
#
# SENSOR: "INA3221" with Voltage1, Current1 and Power1 of the first channel and so on, every second.
# Voltage is that of the load, at the IN- input.
#
# HTU21, HDC1080, INA219, INA226 and ENS210 use the same addresses. The driver takes the chip only
# with its manufacturer and die ID.

#@ solidify:Ina3221
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ina3221 : I2C_Sensor
  static var ADDR = 0x40
  static var NAME = "INA3221"
  static var VOLTAGE = ["Voltage1", "Voltage2", "Voltage3"]
  static var CURRENT = ["Current1", "Current2", "Current3"]
  static var POWER = ["Power1", "Power2", "Power3"]

  var shunts
  var config

  def init(addr, name, shunts)
    self.shunts = shunts != nil ? shunts : [0.1, 0.1, 0.1]
    # Measures all the time, the mean of 16 conversions of 1.1 ms for each input.
    self.config = 0x0527
    for i : 0 .. 2
      if self.shunts[i] != nil self.config |= 0x4000 >> i end
    end
    super(self).init(addr, name)
  end

  def fields(sensor)
    var fields = {}
    for i : 0 .. 2
      if self.shunts[i] != nil
        fields[self.VOLTAGE[i]] = sensor.VOLTAGE
        fields[self.CURRENT[i]] = sensor.CURRENT
        fields[self.POWER[i]] = sensor.POWER
      end
    end
    return fields
  end

  # The die ID first: the manufacturer ID's number resets an HTU21.
  def identify()
    return self.wire.read(self.addr, 0xFF, 2) == 0x3220 &&
      self.wire.read(self.addr, 0xFE, 2) == 0x5449
  end

  def setup()
    return self.wire.write(self.addr, 0x00, self.config, 2) ? 250 : nil
  end

  def measure()
    var i = 0
    while i < 3
      if self.shunts[i] != nil
        var drop = self.wire.read(self.addr, 1 + 2 * i, 2)
        var bus = self.wire.read(self.addr, 2 + 2 * i, 2)
        if drop == nil || bus == nil return nil end
        # Twelve bits and a sign, three bits up: 8 mV and 40 µV for each step.
        drop = self.signed(drop, 16)
        var voltage = self.signed(bus, 16) / 1000.0
        var current = drop > -32768 && drop < 0x7FF8 ? drop * 5E-06 / self.shunts[i] : nil
        self.values[self.VOLTAGE[i]] = voltage
        self.values[self.CURRENT[i]] = current
        self.values[self.POWER[i]] = current != nil ? voltage * current : nil
      end
      i += 1
    end
    # The setting is another one after a reset, and the results are 0.
    if self.wire.read(self.addr, 0x00, 2) != self.config return nil end
    self.publish()
    return 1000
  end
end
