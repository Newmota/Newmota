# Aosong AM2320 temperature and humidity sensor on I2C, written from Aosong's product manual.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Am2320())
# Am2320(addr, name)
#
# SENSOR: "AM2320" with Temperature, Humidity and DewPoint, every 2 s. The sensor always sends the
# result of the reading before.
#
# The address is always 0x5C, which BH1750 and DHT12 use as well, and there is no chip ID: the
# driver takes a device whose answer has the right form and checksum. The question can switch a
# BH1750 off until the next restart. If the log shows a BH1750 or DHT12 at 0x5C instead, enter
# SensorDriver BH1750 0 or SensorDriver DHT12 0 and restart. Run the bus at 100 kHz or less.

#@ solidify:Am2320
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Am2320 : I2C_Sensor
  static var ADDR = 0x5C
  static var NAME = "AM2320"

  var temperature, humidity

  def init(addr, name)
    # The sensor sleeps and wakes up without acknowledging its address.
    newmota.wire_scan(addr != nil ? addr : self.ADDR)
    self.pause(1)
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Humidity": sensor.HUMIDITY,
      "DewPoint": sensor.TEMPERATURE}
  end

  # The sensor has to be awake for 0.8 ms before the question, goes back to sleep after 3 ms and
  # needs 1.5 ms to answer. At the start init() has just woken it.
  def identify()
    var bus = self.wire
    if !bus.detect(self.addr) self.pause(1) end
    bus._begin_transmission(self.addr)
    bus._write(0x03)               # read
    bus._write(0x00)               # from register 0
    bus._write(0x04)               # four of them
    if bus._end_transmission() != 0 return false end
    self.pause(2)
    if bus._request_from(self.addr, 8) != 8 return false end
    var crc = 0xFFFF               # over all eight bytes, its own ones included, it ends at 0
    var head, high, low
    var i = 0
    while i < 8
      var data = bus._read()
      if i < 2 head = i == 0 ? data : (head << 8) | data
      elif i < 4 high = i == 2 ? data : (high << 8) | data
      elif i < 6 low = i == 4 ? data : (low << 8) | data
      end
      crc ^= data
      var bit = 0
      while bit < 8
        crc = crc & 1 ? (crc >> 1) ^ 0xA001 : crc >> 1
        bit += 1
      end
      i += 1
    end
    if crc != 0 || head != 0x0304 return false end
    self.humidity = high / 10.0
    self.temperature = (low & 0x8000 ? -(low & 0x7FFF) : low) / 10.0
    return true
  end

  # The first answer dates from the last reading, however long ago.
  def setup()
    return 2000
  end

  def measure()
    if !self.identify() return nil end
    self.climate(self.temperature, self.humidity)
    return 2000
  end
end
