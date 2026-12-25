# Maxim MAX17043 and MAX17044 fuel gauges for one and two lithium cells on I2C, written from Maxim's
# data sheet 19-4811.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Max17043())
# Max17043(addr, name), Max17044(addr, name); the address is always 0x36.
#
# SENSOR: "MAX17043" with Voltage, BatteryPercentage and Alert, which is 1 once the charge was below
# the threshold, every second. The driver starts with the gauge as it is and does not reset it.
#
# These change the gauge and run only when called:
#   gauge.set_alert(10)   threshold in %, 1 to 32, 4 at power-on; also ends the alert
#   gauge.quick_start()   estimates the charge anew from the voltage, for a battery at rest
#
# The chip has no ID. A device is taken for one when its CONFIG register begins with 0x97, the value
# at power-on. MAX17048 and MAX17049 look the same but count in other units: no values appear when
# the voltage register has bits that are always 0 here.

#@ solidify:Max17043
#@ solidify:Max17044
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Max17043 : I2C_Sensor
  static var ADDR = 0x36
  static var NAME = "MAX17043"
  static var STEP = 0.00125      # V

  def fields(sensor)
    return {"Voltage": sensor.VOLTAGE, "BatteryPercentage": sensor.BATTERY, "Alert": sensor.COUNT}
  end

  def config()
    return self.wire.read(self.addr, 0x0C, 2)
  end

  def identify()
    var config = self.config()
    return config != nil && config >> 8 == 0x97
  end

  # Ends the sleep mode, which is on when Tasmota went into deep sleep before.
  def setup()
    var config = self.config()
    if config == nil return nil end
    if config & 0x80 == 0 return 0 end
    return self.wire.write(self.addr, 0x0C, config & 0xFF7F, 2) ? 750 : nil
  end

  def set_alert(percent)
    return self.wire.write(self.addr, 0x0C, 0x9700 | ((32 - percent) & 0x1F), 2)
  end

  def quick_start()
    return self.wire.write(self.addr, 0x06, 0x4000, 2)
  end

  def measure()
    var voltage = self.wire.read(self.addr, 0x02, 2)
    var charge = self.wire.read(self.addr, 0x04, 2)
    var config = self.config()
    # The voltage is 0 for 125 ms after power-on.
    if voltage == nil || voltage == 0 || voltage & 15 != 0 || charge == nil || config == nil
      return nil
    end
    self.values["Voltage"] = (voltage >> 4) * self.STEP
    self.values["BatteryPercentage"] = charge < 25600 ? charge / 256.0 : 100
    self.values["Alert"] = (config >> 5) & 1
    self.publish()
    return 1000
  end
end

class Max17044 : Max17043
  static var NAME = "MAX17044"
  static var STEP = 0.0025
end
