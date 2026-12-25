# Senseair S8, S88, K30 and K70 CO2 sensors on a UART (Modbus).
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TxD goes to rx, its RxD to tx; signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var co2 = SenseairS8(RX_PIN, TX_PIN)   # or SenseairS88, SenseairK30, SenseairK70
#               newmota.add_driver(co2)
#
# SENSOR: CarbonDioxide in ppm, under Tasmota's names "S8", "S88" and "Kx0"; the S88 also gives
# Temperature, the K70 (a K30 with a sensor for both) Temperature and Humidity.
#
# These change the sensor and run only when called:
#   co2.calibrate()       the air around it is 400 ppm now; the log says whether it worked
#   co2.set_abc(0)        no self-calibration; otherwise its period in hours, often 180
#
# Registers and the read of several at once follow Senseair's "Modbus on Senseair S8" TDE2067 and
# "Modbus on K30" TDE2336. The scale of 1/100 for temperature and humidity, and that an S88 has the
# same input registers with the temperature in IR5, are known only from Tasmota's driver.

#@ solidify:Senseair
#@ solidify:SenseairS8
#@ solidify:SenseairS88
#@ solidify:SenseairK30
#@ solidify:SenseairK70
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Senseair : Serial_Sensor
  static var TIMEOUT = 20
  static var INTERVAL = 4        # seconds between readings
  static var REGISTERS = 4       # input registers to read: status, two unused, CO2, ...

  var wait          # seconds until the next reading
  var queue         # requests to send one per second instead of a reading; nil is a pause

  def init(rx, tx, name)
    self.queue = []
    super(self).init(rx, tx, name)
    self.wait = 0
  end

  def fields(sensor)
    var fields = {"CarbonDioxide": sensor.CO2}
    if self.REGISTERS > 4 fields["Temperature"] = sensor.TEMPERATURE end
    if self.REGISTERS > 5 fields["Humidity"] = sensor.HUMIDITY end
    return fields
  end

  def crc(buf, at, count)
    var crc = 0xFFFF
    for i : at .. at + count - 1
      crc ^= buf[i]
      for bit : 0 .. 7
        crc = crc & 1 ? (crc >> 1) ^ 0xA001 : crc >> 1
      end
    end
    return crc
  end

  # Address FE is any sensor. A write (function 6) has its value where a read has its count.
  def send(function, register, value)
    var data = bytes("FE")
    data.add(function, 1)
    data.add(register, -2)
    data.add(value, -2)
    data.add(self.crc(data, 0, 6), 2)
    self.port.write(data)
  end

  # Clears the acknowledgement, starts the calibration, and reads the acknowledgement 3 s later.
  def calibrate()
    self.queue = [[6, 0, 0], [6, 1, 0x7C06], nil, nil, nil, [3, 0, 1]]
  end

  def set_abc(hours)
    self.queue.push([6, 31, hours])
  end

  def every_second()
    super(self).every_second()
    if self.queue.size() > 0
      var next = self.queue.pop(0)
      if next != nil self.send(next[0], next[1], next[2]) end
      return
    end
    if self.wait == 0
      self.send(4, 0, self.REGISTERS)
      self.wait = self.INTERVAL
    end
    self.wait -= 1
  end

  def frame_size(buf, at)
    if buf[at] != 0xFE return 0 end
    if at + 2 >= buf.size() return 3 end
    var function = buf[at + 1]
    if function == 3 || function == 4 return buf[at + 2] <= 12 ? 5 + buf[at + 2] : 0 end
    return function == 6 ? 8 : function > 0x80 ? 5 : 0
  end

  def frame(buf, at, count)
    if self.crc(buf, at, count - 2) != buf.get(at + count - 2, 2) return false end
    var function = buf[at + 1]
    if function == 3
      log("SEN: calibration " + (buf[at + 4] & 0x20 ? "done" : "failed"), 2)
    elif function > 0x80
      log("SEN: request refused, exception " + str(buf[at + 2]), 2)
    elif function == 4 && buf[at + 2] == 2 * self.REGISTERS
      if buf[at + 4] & 1             # fatal error
        self.clear()
        return true
      end
      self.values["CarbonDioxide"] = buf.get(at + 9, -2)
      if self.REGISTERS > 4 self.values["Temperature"] = buf.geti(at + 11, -2) / 100.0 end
      if self.REGISTERS > 5 self.values["Humidity"] = buf.get(at + 13, -2) / 100.0 end
      self.publish()
    end
    return true
  end
end

class SenseairS8 : Senseair
  static var NAME = "S8"
end

class SenseairS88 : Senseair
  static var NAME = "S88"
  static var REGISTERS = 5
end

class SenseairK30 : Senseair
  static var NAME = "Kx0"
end

class SenseairK70 : Senseair
  static var NAME = "Kx0"
  static var REGISTERS = 6
end
