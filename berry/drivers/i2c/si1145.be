# Silicon Labs Si1145, Si1146 and Si1147 light sensors on I2C, written from Silicon Labs' data
# sheet Si1145/46/47, revision 1.1.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Si1145())
# Si1145(addr, name); address 0x60.
#
# SENSOR: "SI1145" with UvIndex and, as counts of the converter, Illuminance and Infrared, every
# second. The range is set for sunlight. The distance measurement with infrared LEDs is not used.

#@ solidify:Si1145
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Si1145 : I2C_Sensor
  static var ADDR = 0x60
  static var NAME = "SI1145"
  # Parameters and their values: measure UV index, infrared and visible light; high range for
  # visible light; high range for infrared.
  static var PARAMETERS = [0x01, 0xB0, 0x12, 0x20, 0x1F, 0x20]

  var response      # response register before the measurement

  def fields(sensor)
    return {"Illuminance": sensor.COUNT, "Infrared": sensor.COUNT, "UvIndex": sensor.UV_INDEX}
  end

  def identify()
    var part = self.wire.read(self.addr, 0x00, 1)
    return part != nil && part >= 0x45 && part <= 0x47
  end

  def setup()
    return self.wire.write(self.addr, 0x18, 0x01, 1) ? 25 : nil        # reset
  end

  # Phases 0 to 3 store the parameters, 4 starts a measurement and 5 reads it.
  def measure()
    var phase = self.phase
    if phase == 0
      # Key for normal operation, coefficients of the UV index.
      if !self.wire.write(self.addr, 0x07, 0x17, 1) ||
        !self.wire.write(self.addr, 0x13, 0x29890200, 4) return nil end
    elif phase < 4
      if self.wire.read(self.addr, 0x2E, 1) != self.PARAMETERS[2 * phase - 1] return nil end
    end
    if phase < 3
      self.phase = phase + 1
      return self.wire.write(self.addr, 0x17, self.PARAMETERS[2 * phase + 1], 1) &&
        self.wire.write(self.addr, 0x18, 0xA0 | self.PARAMETERS[2 * phase], 1) ? 25 : nil
    end
    var response = self.wire.read(self.addr, 0x20, 1)
    if response == nil return nil end
    if phase < 5
      self.phase = 4
      # An error stays until this command that does nothing.
      if response >= 0x80 return self.wire.write(self.addr, 0x18, 0x00, 1) ? 25 : nil end
      self.response = response
      self.phase = 5
      return self.wire.write(self.addr, 0x18, 0x06, 1) ? 25 : nil
    end
    self.phase = 4
    # The chip counts the commands it has finished, and a reset clears the key.
    if response == self.response || response == 0x80 ||
      self.wire.read(self.addr, 0x07, 1) != 0x17 return nil end
    var visible = self.wire.read(self.addr, 0x22, -2)
    var infrared = self.wire.read(self.addr, 0x24, -2)
    var index = self.wire.read(self.addr, 0x2C, -2)
    if visible == nil || infrared == nil || index == nil return nil end
    self.values["Illuminance"] = visible < 65535 ? visible : nil       # 65535 is an overflow
    self.values["Infrared"] = infrared < 65535 ? infrared : nil
    self.values["UvIndex"] = index < 65535 ? index / 100.0 : nil
    self.publish()
    return 750
  end
end
