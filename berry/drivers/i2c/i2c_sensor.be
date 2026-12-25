# I2C_Sensor: base class for sensors on I2C, on I2C_Driver.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be first.
#
# class MyChip : I2C_Sensor
#   static var ADDR = 0x40
#   static var NAME = "MYCHIP"
#   def fields(sensor) return {"Temperature": sensor.TEMPERATURE} end
#   def identify() return self.wire.read(self.addr, 0x0F, 1) == 0x42 end
#   def setup() return self.wire.write(self.addr, 0x20, 1, 1) ? 100 : nil end
#   def measure()
#     var raw = self.wire.read(self.addr, 0x28, 2)
#     if raw == nil return nil end
#     self.values["Temperature"] = raw / 256.0
#     self.publish()
#     return 1000
#   end
# end
#
# identify() tells whether the expected chip answers, by an ID where it has one. setup() and
# measure() return the milliseconds until the next step, or nil when something failed. All values
# are then dropped, and identify() and setup() run again every second until the chip is back.

#@ solidify:I2C_Sensor
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class I2C_Sensor : I2C_Driver
  var sensor, values
  var ready         # the chip is set up
  var phase         # step within measure(), 0 after setup()
  var due           # time of the next step

  def init(addr, name)
    super(self).init(def (chip) return chip.identify() ? chip.NAME : nil end,
      addr != nil ? addr : self.ADDR)
    if self.wire == nil return end
    import sensor
    self.values = {}
    self.ready = false
    self.due = newmota.millis()
    self.sensor = sensor.add(name != nil ? name : self.NAME, self.fields(sensor))
  end

  def setup() return 0 end

  def every_250ms()
    if self.wire == nil || !newmota.time_reached(self.due) return end
    var wait
    if self.ready
      wait = self.measure()
      if wait == nil self.clear() end
    elif self.identify()
      self.phase = 0
      wait = self.setup()
    end
    self.ready = wait != nil
    self.due = newmota.millis(wait != nil ? wait : 1000)
  end

  def publish()
    self.sensor.set(self.values)
  end

  # Publishes temperature and humidity with the dew point, computed as for native sensors.
  def climate(temperature, humidity)
    import math
    if humidity > 100 humidity = 100 end
    self.values["Temperature"] = temperature
    self.values["Humidity"] = humidity
    var dew_point
    if humidity > 0
      var gamma = math.log(humidity / 100.0) + 17.62 * temperature / (243.5 + temperature)
      dew_point = 243.5 * gamma / (17.62 - gamma)
    end
    self.values["DewPoint"] = dew_point
    self.publish()
  end

  def clear()
    for field : self.values.keys()
      self.values[field] = nil
    end
    self.publish()
  end

  # Sends one byte: a command, or a register number for a later receive().
  def command(code)
    self.wire._begin_transmission(self.addr)
    self.wire._write(code)
    return self.wire._end_transmission() == 0
  end

  # Reads 1 to 4 bytes, high byte first, without sending a register number.
  def receive(count)
    if self.wire._request_from(self.addr, count) != count return nil end
    var value = 0
    while count > 0
      value = (value << 8) | self.wire._read()
      count -= 1
    end
    return value
  end

  # Waits at least so many milliseconds, for the short gaps of a protocol. newmota.delay() ends with
  # the next tick of the system, which comes too early or too late for them.
  def pause(ms)
    var until = newmota.millis(ms + 1)
    while !newmota.time_reached(until) end
  end

  # CRC-8 of count bytes of a buffer from at on, highest bit first, with a start value.
  static def crc8(buf, at, count, polynomial, crc)
    while count > 0
      crc ^= buf[at]
      var bit = 8
      while bit > 0
        crc = crc & 0x80 ? ((crc << 1) ^ polynomial) & 0xFF : crc << 1
        bit -= 1
      end
      at += 1
      count -= 1
    end
    return crc
  end

  # For Sensirion chips: a 16-bit command and a list of 16-bit values, each sent with its checksum.
  def send_words(code, words)
    var data = bytes()
    data.add(code & 0xFF, 1)
    if words != nil
      for word : words
        data.add(word, -2)
        data.add(self.crc8(data, data.size() - 2, 2, 0x31, 0xFF), 1)
      end
    end
    return self.wire.write_bytes(self.addr, code >> 8, data)
  end

  # Their answer: so many 16-bit values as bytes, or nil when a checksum is wrong.
  def receive_words(count)
    var wire = self.wire
    if wire._request_from(self.addr, 3 * count) != 3 * count return nil end
    var data = bytes(-2 * count)
    var at = 0
    while at < 2 * count
      data[at] = wire._read()
      data[at + 1] = wire._read()
      if self.crc8(data, at, 2, 0x31, 0xFF) != wire._read() return nil end
      at += 2
    end
    return data
  end

  # Two's complement of so many bits.
  static def signed(value, bits)
    var sign = 1 << (bits - 1)
    return (value ^ sign) - sign
  end

  def deinit()
    if self.sensor != nil self.sensor.remove() end
  end
end
