# Vishay VEML6075 ultraviolet sensor on I2C, written from Vishay's data sheet 84304.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Veml6075())
# Veml6075(addr, name); the address is always 0x10.
#
# SENSOR: "VEML6075" with UvIndex and the counts UvaIntensity and UvbIntensity, freed from visible
# and infrared light, every second.
#
# A VEML7700 has the same address; the ID tells them apart.
#
# Vishay's application note 84339 was not available: the four coefficients of the compensation and
# the two of the UV index, for a sensor without a cover, are known only from Tasmota's driver.

#@ solidify:Veml6075
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Veml6075 : I2C_Sensor
  static var ADDR = 0x10
  static var NAME = "VEML6075"

  def fields(sensor)
    return {"UvaIntensity": sensor.COUNT, "UvbIntensity": sensor.COUNT, "UvIndex": sensor.UV_INDEX}
  end

  def identify()
    return self.wire.read(self.addr, 0x0C, -2) == 0x0026
  end

  # Measures all the time, for 100 ms.
  def setup()
    return self.write16LE(0x00, 0x0010) ? 250 : nil
  end

  def measure()
    var uva = self.wire.read(self.addr, 0x07, -2)
    var uvb = self.wire.read(self.addr, 0x09, -2)
    var visible = self.wire.read(self.addr, 0x0A, -2)
    var infrared = self.wire.read(self.addr, 0x0B, -2)
    # The setting is 0 after a reset.
    if uva == nil || uvb == nil || visible == nil || infrared == nil ||
      self.wire.read(self.addr, 0x00, -2) != 0x0010 return nil end
    if uva == 65535 || uvb == 65535 || visible == 65535 || infrared == 65535
      self.clear()                                                     # too bright
      return 1000
    end
    uva -= 2.22 * visible + 1.33 * infrared
    uvb -= 2.95 * visible + 1.74 * infrared
    if uva < 0 uva = 0 end
    if uvb < 0 uvb = 0 end
    self.values["UvaIntensity"] = int(uva)
    self.values["UvbIntensity"] = int(uvb)
    self.values["UvIndex"] = (uva * 0.001461 + uvb * 0.002591) / 2
    self.publish()
    return 1000
  end
end
