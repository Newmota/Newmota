# IKEA Vindriktning air quality sensor (Cubic PM1006) on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The TX of the particle sensor inside goes to rx. Cubic gives its level as 4.5 V: use a divider for
# a chip whose pins do not tolerate it. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var ikea = Vindriktning(RX_PIN)
#               newmota.add_driver(ikea)
#
# SENSOR: "VINDRIKTNING" with PM2.5 in µg/m³. The device measures for some seconds, then rests; a
# value stays for 60 s.
#
# Start byte, length and checksum follow Cubic's PM1006K data sheet. The frame itself, 20 bytes with
# PM2.5 in bytes 5 and 6 that the board's own controller asks for, is known only from Tasmota.

#@ solidify:Vindriktning
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Vindriktning : Serial_Sensor
  static var NAME = "VINDRIKTNING"
  static var TIMEOUT = 60

  def init(rx, name)
    super(self).init(rx, nil, name)
  end

  def fields(sensor)
    return {"PM2.5": sensor.PM}
  end

  def frame_size(buf, at)
    if buf[at] != 0x16 || (at + 1 < buf.size() && buf[at + 1] != 0x11) return 0 end
    return 20
  end

  def frame(buf, at, count)
    if buf[at + 2] != 0x0B || (self.sum(buf, at, count) & 0xFF) != 0 return false end
    self.values["PM2.5"] = buf.get(at + 5, -2)
    self.publish()
    return true
  end
end
