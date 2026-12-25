# Cubic CM1106 and CM1107 CO2 sensors on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TX goes to rx, its RX to tx; its CTRL pin stays open for UART. Supply 5 V, signals
# 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var co2 = Cm1106(RX_PIN, TX_PIN)
#               newmota.add_driver(co2)
#
# SENSOR: "CM11" with CarbonDioxide in ppm, no value while the sensor heats up or reports an error.
#
# These change the sensor and run only when called:
#   co2.set_abc(true, 7)  self-calibration every 1 to 30 days, or set_abc(false)
#   co2.calibrate(400)    the air around it has this many ppm now
#   co2.version()         logs the firmware version; changes nothing
#
# Commands follow Cubic's data sheets of the CM1106-C, CM1106H-NS and CM1107N.

#@ solidify:Cm1106
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Cm1106 : Serial_Sensor
  static var NAME = "CM11"
  static var TIMEOUT = 20
  static var INTERVAL = 4        # seconds between readings

  var wait          # seconds until the next reading

  def init(rx, tx, name)
    super(self).init(rx, tx, name)
    self.wait = 0
  end

  def fields(sensor)
    return {"CarbonDioxide": sensor.CO2}
  end

  # data: command and its values.
  def send(data)
    var frame = bytes("11")
    frame.add(data.size(), 1)
    frame .. data
    frame.add(-self.sum(frame, 0, frame.size()) & 0xFF, 1)
    self.port.write(frame)
  end

  def set_abc(on, days)
    var data = bytes("1064")
    data.add(on ? 0 : 2, 1)
    data.add(days != nil ? days : 7, 1)
    data.add(400, -2)                # ppm of fresh air
    data.add(0x64, 1)
    self.send(data)
  end

  def calibrate(ppm)
    var data = bytes("03")
    data.add(ppm, -2)
    self.send(data)
  end

  def version() self.send(bytes("1E")) end

  def every_second()
    super(self).every_second()
    if self.wait == 0
      self.send(bytes("01"))
      self.wait = self.INTERVAL
    end
    self.wait -= 1
  end

  def frame_size(buf, at)
    if buf[at] != 0x16 return 0 end
    if at + 1 >= buf.size() return 2 end
    return buf[at + 1] > 0 && buf[at + 1] < 32 ? 3 + buf[at + 1] : 0
  end

  def frame(buf, at, count)
    if (self.sum(buf, at, count) & 0xFF) != 0 return false end
    var command = buf[at + 2]
    if command == 0x1E
      log("CM1: version " + buf[at + 3 .. at + count - 2].asstring(), 2)
    elif command == 1 && count >= 8
      # Status bit 0: heating up, bit 1: sensor error
      self.values["CarbonDioxide"] = buf[at + 5] & 3 ? nil : buf.get(at + 3, -2)
      self.publish()
    end
    return true
  end
end
