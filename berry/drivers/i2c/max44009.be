# Maxim MAX44009 light sensor on I2C, written from Maxim's data sheet 19-5719.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Max44009())
# Max44009(addr, name); address 0x4A with A0 low, 0x4B with A0 high.
#
# SENSOR: "MAX44009" with Illuminance in lx, every second.
#
# The chip has no ID. As in Tasmota, a device is taken for one when its threshold registers, which
# nothing writes, have their start values. ADS1115, LM75AD and TC74 use the same addresses.

#@ solidify:Max44009
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Max44009 : I2C_Sensor
  static var ADDR = 0x4A
  static var NAME = "MAX44009"

  def fields(sensor)
    return {"Illuminance": sensor.ILLUMINANCE}
  end

  def identify()
    return self.wire.read(self.addr, 0x05, 1) == 0xFF &&
      self.wire.read(self.addr, 0x06, 1) == 0x00 && self.wire.read(self.addr, 0x07, 1) == 0xFF
  end

  # Measures all the time and sets its range itself.
  def setup()
    return self.wire.write(self.addr, 0x02, 0x80, 1) ? 1000 : nil
  end

  def measure()
    var high = self.wire.read(self.addr, 0x03, 1)
    var low = self.wire.read(self.addr, 0x04, 1)
    # The data sheet joins both reads without a stop, which wire cannot. When the first byte has
    # changed in between, the second is read again.
    var again = self.wire.read(self.addr, 0x03, 1)
    if again != high
      high = again
      low = self.wire.read(self.addr, 0x04, 1)
    end
    var config = self.wire.read(self.addr, 0x02, 1)
    if high == nil || low == nil || config == nil || config & 0x80 == 0 return nil end
    var exponent = high >> 4
    self.values["Illuminance"] = exponent < 15 ?                       # 15 is too bright
      (((high & 15) << 4) | (low & 15)) * (1 << exponent) * 0.045 : nil
    self.publish()
    return 1000
  end
end
