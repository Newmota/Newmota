# HC8 CO2 sensor on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TX goes to rx; it sends a value each second on its own. Supply 5 V, signals 3.3 V.
# Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var co2 = Hc8(RX_PIN)
#               newmota.add_driver(co2)
#
# SENSOR: "HC8" with CarbonDioxide in ppm.
#
# The frame comes from a published analysis of the sensor that quotes its data sheet; the data sheet
# itself was not available. The checksum covers bytes 0 to 14, as in the frames recorded there and
# in Tasmota's driver, while the data sheet's example leaves out byte 14.

#@ solidify:Hc8
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hc8 : Serial_Sensor
  static var NAME = "HC8"

  def init(rx, name)
    super(self).init(rx, nil, name)
  end

  def fields(sensor)
    return {"CarbonDioxide": sensor.CO2}
  end

  def frame_size(buf, at)
    if buf[at] != 0x42 || (at + 1 < buf.size() && buf[at + 1] != 0x4D) return 0 end
    return 16
  end

  def frame(buf, at, count)
    if (self.sum(buf, at, 15) & 0xFF) != buf[at + 15] return false end
    self.values["CarbonDioxide"] = buf.get(at + 6, -2)
    self.publish()
    return true
  end
end
