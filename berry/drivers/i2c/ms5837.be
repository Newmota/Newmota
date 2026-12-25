# TE Connectivity MS5837-02BA and MS5837-30BA pressure sensors on I2C, written from TE's data
# sheets.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Ms5837())
#               newmota.add_driver(Ms5837(nil, "MS5837", 2.85, 30))
# Ms5837(addr, name, offset, bar); the address is always 0x76.
#   offset  hPa added to the pressure, 0 by default
#   bar     2 or 30, the range of a sensor whose memory does not name its type
#
# SENSOR: "MS5837" with Temperature and Pressure, every second.
#
# BME280, BMP280, SPL06-007 and HP303B use the same address. The driver takes a chip whose memory
# has the right checksum and a known type: 0x00 and 0x15 for 2 bar, 0x1A for 30 bar. Any other type
# needs bar.

#@ solidify:Ms5837
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ms5837 : I2C_Sensor
  static var ADDR = 0x76
  static var NAME = "MS5837"

  var offset, bar
  var c             # seven words of the memory; the last six are the coefficients C1 to C6
  var deep          # 30 bar
  var pressure      # raw value

  def init(addr, name, offset, bar)
    self.offset = offset != nil ? offset : 0
    self.bar = bar
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Pressure": sensor.PRESSURE}
  end

  def identify()
    if !self.command(0x1E) return false end
    self.pause(3)                                                      # reset, 2.8 ms
    var c = []
    var crc = 0
    for i : 0 .. 7
      var word = i < 7 ? self.fetch(0xA0 + 2 * i, 2) : 0
      if word == nil return false end
      c.push(word)
      if i == 0 word &= 0x0FFF end                                     # without the CRC itself
      for shift : 0 .. 1
        crc ^= shift == 0 ? word >> 8 : word & 0xFF
        for bit : 0 .. 7
          crc = crc & 0x8000 ? ((crc << 1) ^ 0x3000) & 0xFFFF : crc << 1
        end
      end
    end
    if crc >> 12 != c[0] >> 12 || c[1] == 0 return false end
    var model = (c[0] >> 5) & 0x7F
    if self.bar != nil self.deep = self.bar == 30
    elif model == 0x1A self.deep = true
    elif model == 0x00 || model == 0x15 self.deep = false
    else return false
    end
    self.c = c
    return true
  end

  # The chip wants a stop between command and answer, unlike wire.read().
  def fetch(code, count)
    return self.command(code) ? self.receive(count) : nil
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.command(0x48) ? 20 : nil         # pressure, 9 ms with 4096 samples
    end
    var raw = self.fetch(0x00, 3)
    if raw == nil || raw == 0 return nil end       # 0 without a finished conversion
    if self.phase == 1
      self.phase = 2
      self.pressure = raw
      return self.command(0x58) ? 20 : nil         # temperature
    end
    self.phase = 0
    self.convert(self.pressure, raw)
    self.publish()
    return 500
  end

  def convert(pressure, temperature)
    var c = self.c
    var dt = temperature - c[5] * 256.0
    var t = 2000 + dt * c[6] / 8388608             # 0.01 °C
    var off = c[2] * 65536.0 + c[4] * dt / 128
    var sens = c[1] * 32768.0 + c[3] * dt / 256
    var low = t < 2000
    var square = (t - 2000) * (t - 2000)
    if self.deep
      if low
        off -= 1.5 * square
        sens -= 0.625 * square
        if t < -1500
          square = (t + 1500) * (t + 1500)
          off -= 7 * square
          sens -= 4 * square
        end
      else
        off -= square / 16
      end
      t -= low ? 3 * dt * dt / 8589934592.0 : dt * dt / 68719476736.0
    else
      # Twice the 30 bar sensor's, and the pressure comes in 0.01 hPa instead of 0.1 hPa.
      off *= 2
      sens *= 2
      if low
        off -= 3.875 * square
        sens -= 1.96875 * square
        t -= 11 * dt * dt / 34359738368.0
      end
    end
    var p = pressure * sens / 2097152 - off
    self.values["Temperature"] = t / 100
    self.values["Pressure"] = p / (self.deep ? 81920 : 3276800) + self.offset
  end
end
