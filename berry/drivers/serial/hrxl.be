# MaxBotix HRXL-MaxSonar-WR ultrasonic distance sensors with TTL output (MB738x) on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Pin 5 of the sensor goes to rx. The MB736x send inverted signals and do not fit. Not tested on
# hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var sonar = Hrxl(RX_PIN)             # Hrxl10m(...) for a 10 m model
#               newmota.add_driver(sonar)
#
# SENSOR: "HRXL" with Distance in m, where Tasmota has cm: the mean of a second, no value without a
# target. The sensor shows 0.3 m, or 0.5 m for a 10 m model, for everything nearer.
#
# The format follows MaxBotix' HRXL-MaxSonar-WR data sheet.

#@ solidify:Hrxl
#@ solidify:Hrxl10m
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hrxl : Serial_Sensor
  static var NAME = "HRXL"
  static var NOTHING = 5000      # mm sent when there is no target

  var total, count  # of the readings since the last second

  def init(rx, name)
    self.total = 0
    self.count = 0
    super(self).init(rx, nil, name)
  end

  def fields(sensor)
    return {"Distance": sensor.DISTANCE}
  end

  def every_second()
    super(self).every_second()
    if self.count > 0
      self.values["Distance"] = self.total / self.count / 1000.0
      self.publish()
      self.total = 0
      self.count = 0
    end
  end

  def frame_size(buf, at)
    return buf[at] == 0x52 ? 6 : 0
  end

  # "R", four digits, carriage return
  def frame(buf, at, count)
    var mm = 0
    for i : at + 1 .. at + 4
      if buf[i] < 0x30 || buf[i] > 0x39 return false end
      mm = mm * 10 + buf[i] - 0x30
    end
    if buf[at + 5] != 0x0D return false end
    if mm < self.NOTHING
      self.total += mm
      self.count += 1
    elif self.count == 0
      self.values["Distance"] = nil
      self.publish()
    end
    return true
  end
end

class Hrxl10m : Hrxl
  static var NOTHING = 9999
end
