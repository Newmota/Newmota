# DYP-ME007 ultrasonic distance sensors with serial output (ME007YS, A02YYUW) on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TX goes to rx; its RX stays open. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var dyp = Dyp(RX_PIN)
#               newmota.add_driver(dyp)
#
# SENSOR: "DYP" with Distance in m, where Tasmota has cm. Out of the range of 0.28 to 4.5 m there is
# no value; Tasmota shows 0 or 499.9 then.
#
# The frame and the range follow DFRobot's data sheet of the ME007YS, SEN0312.

#@ solidify:Dyp
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Dyp : Serial_Sensor
  static var NAME = "DYP"

  var fresh         # true when a frame came since the last second

  def init(rx, name)
    super(self).init(rx, nil, name)
  end

  def fields(sensor)
    return {"Distance": sensor.DISTANCE}
  end

  def every_second()
    super(self).every_second()
    if self.fresh self.publish() end
    self.fresh = false
  end

  def frame_size(buf, at)
    return buf[at] == 0xFF ? 4 : 0
  end

  # Up to ten frames come in a second; the last one counts.
  def frame(buf, at, count)
    if (self.sum(buf, at, 3) & 0xFF) != buf[at + 3] return false end
    var mm = buf.get(at + 1, -2)
    self.values["Distance"] = mm >= 280 && mm <= 4500 ? mm / 1000.0 : nil
    self.fresh = true
    return true
  end
end
