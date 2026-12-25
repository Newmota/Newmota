# InvenSense MPU6050, MPU6886 and MPU9250 motion sensors on I2C, written from their register maps,
# revisions 4.0, 1.1 and 1.4.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Mpu6050())
#               newmota.add_driver(Mpu6886())        # the MPU9250 as well
# Mpu6050(addr, name), Mpu6886(addr, name); address 0x68, or 0x69 with the AD0 pin high.
#
# SENSOR, every second, the state of one moment:
#   "MPU6050"     Temperature, AccelXAxis, AccelYAxis, AccelZAxis (16384 for 1 g, up to 2 g) and
#                 GyroXAxis, GyroYAxis, GyroZAxis (131 for 1 °/s, up to 250 °/s), raw as in Tasmota
#   "MPU6886" or "MPU9250"    AX, AY, AZ in mg (1/1000 g) up to 8 g; GX, GY, GZ in °/s up to 2000
#
# Tasmota adds 35.53 to the temperature of the MPU6050 where the register map has 36.53, as here.
# Its yaw, pitch and roll, off by default, need a program by InvenSense and are left out. The
# magnetometer of the MPU9250 is not read, as in Tasmota.
#
# The chip is taken by its ID; that of its successors and of many imitations differs. The DS1307 and
# DS3231 clocks use 0x68, the SPS30 and SEN5x 0x69.

#@ solidify:Mpu6050
#@ solidify:Mpu6886
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Mpu6050 : I2C_Sensor
  static var ADDR = 0x68
  static var NAME = "MPU6050"
  static var FIELDS = ["AccelXAxis", "AccelYAxis", "AccelZAxis",
    "GyroXAxis", "GyroYAxis", "GyroZAxis"]
  static var RANGES = 0x0000       # gyroscope and accelerometer, registers 0x1B and 0x1C

  def fields(sensor)
    var fields = {}
    for field : self.FIELDS
      fields[field] = self.unit(sensor, field)
    end
    if self.RANGES == 0 fields["Temperature"] = sensor.TEMPERATURE end
    return fields
  end

  def unit(sensor, field) return sensor.COUNT end

  def identify()
    var id = self.wire.read(self.addr, 0x75, 1)
    return id != nil && id & 0x7E == 0x68
  end

  def setup() return self.write8(0x6B, 0x80) ? 100 : nil end       # reset

  def measure()
    if self.phase == 0
      self.phase = 1
      # Awake, clock from the gyroscope, which takes up to 100 ms.
      return self.write8(0x6B, 0x01) && self.write8(0x1B, self.RANGES >> 8) &&
        self.write8(0x1C, self.RANGES & 0xFF) ? 250 : nil
    end
    var wire = self.wire
    var data = wire.read_bytes(self.addr, 0x3B, 14)
    # Asleep or with other ranges after a reset.
    if data == nil || wire.read(self.addr, 0x6B, 1) != 0x01 ||
      wire.read(self.addr, 0x1B, 2) != self.RANGES return nil end
    self.convert(data)
    self.publish()
    return 1000
  end

  # Acceleration, temperature and rotation as 16-bit values.
  def convert(data)
    var at = 0
    while at < 6
      var field = self.FIELDS[at]
      self.values[field] = data.geti(at < 3 ? 2 * at : 2 * at + 2, -2)
      at += 1
    end
    self.values["Temperature"] = data.geti(6, -2) / 340.0 + 36.53
  end
end

class Mpu6886 : Mpu6050
  static var FIELDS = ["AX", "AY", "AZ", "GX", "GY", "GZ"]
  static var RANGES = 0x1810

  var NAME          # "MPU6886" or "MPU9250", by the ID

  def unit(sensor, field) return [field[0] == "A" ? "mg" : "°/s", 0] end

  def identify()
    var id = self.wire.read(self.addr, 0x75, 1)
    self.NAME = id == 0x19 ? "MPU6886" : "MPU9250"
    return id == 0x19 || id == 0x71
  end

  def convert(data)
    var at = 0
    while at < 6
      var field = self.FIELDS[at]
      var value = data.geti(at < 3 ? 2 * at : 2 * at + 2, -2) * (at < 3 ? 8000.0 : 2000.0) / 32768
      self.values[field] = int(value < 0 ? value - 0.5 : value + 0.5)
      at += 1
    end
  end
end
