# Melexis MLX90614 infrared thermometer on I2C, written from Melexis' data sheet, revision 21.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Mlx90614())
# Mlx90614(addr, name); address 0x5A unless another one was programmed.
#
# SENSOR: "MLX90614" with OBJTMP, the temperature of what the sensor sees, and AMBTMP, its own,
# every second.
#
# The address is also that of CCS811, iAQ-Core and MPR121. The driver takes a chip whose
# answer has the right checksum and a possible temperature, and never writes to it: emissivity and
# address in its EEPROM stay as they are.

#@ solidify:Mlx90614
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Mlx90614 : I2C_Sensor
  static var ADDR = 0x5A
  static var NAME = "MLX90614"

  def fields(sensor)
    return {"OBJTMP": sensor.TEMPERATURE, "AMBTMP": sensor.TEMPERATURE}
  end

  # A register with its checksum, a CRC-8 that includes both address bytes and the register number.
  def fetch(reg)
    var raw = self.wire.read(self.addr, reg, 3)
    if raw == nil return nil end
    var frame = bytes(-5)
    frame[0] = self.addr << 1
    frame[1] = reg
    frame[2] = frame[0] | 1
    frame.set(3, raw >> 8, -2)
    if self.crc8(frame, 0, 5, 0x07, 0) != raw & 0xFF return nil end
    return (raw >> 16) | (raw & 0xFF00)            # low byte first
  end

  # The chip's own temperature in steps of 0.02 K, limited to -38.2 to 125 °C.
  def ambient()
    var raw = self.fetch(0x06)
    return raw != nil && raw >= 0x2DE4 && raw <= 0x4DC4 ? raw : nil
  end

  def identify() return self.ambient() != nil end

  def measure()
    var ambient = self.ambient()
    var object = self.fetch(0x07)
    if ambient == nil || object == nil return nil end
    self.values["AMBTMP"] = ambient / 50.0 - 273.15
    # The highest bit reports an error; the scale starts at -70.01 °C.
    self.values["OBJTMP"] = object >= 0x27AD && object < 0x8000 ? object / 50.0 - 273.15 : nil
    self.publish()
    return 1000
  end
end
