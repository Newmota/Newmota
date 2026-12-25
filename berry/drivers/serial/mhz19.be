# Winsen MH-Z19B CO2 sensor on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's Tx goes to rx, its Rx to tx. Supply 5 V, signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var co2 = Mhz19(RX_PIN, TX_PIN)
#               newmota.add_driver(co2)
#
# SENSOR: "MHZ19B" with CarbonDioxide in ppm and Temperature, that inside the sensor.
#
# These change the sensor and run only when called:
#   co2.set_abc(false)    no self-calibration. The sensor takes the lowest value of a day for
#                         400 ppm, which is wrong in a room that is never aired.
#   co2.zero()            the air around it is 400 ppm now, after 20 minutes in fresh air
#   co2.set_range(5000)   measuring range in ppm
#
# Commands follow Winsen's MH-Z19B manuals V1.0 and V1.4. Known only from Tasmota's driver:
# temperature + 40 in byte 4, status 1 in byte 5 and 15000 in bytes 6 and 7 while the sensor starts.

#@ solidify:Mhz19
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Mhz19 : Serial_Sensor
  static var NAME = "MHZ19B"
  static var TIMEOUT = 64
  static var INTERVAL = 8        # seconds between readings

  var wait          # seconds until the next reading

  def init(rx, tx, name)
    super(self).init(rx, tx, name)
    self.wait = 0
  end

  def fields(sensor)
    return {"CarbonDioxide": sensor.CO2, "Temperature": sensor.TEMPERATURE}
  end

  # A command with its value in the third and the last two data bytes.
  def send(command, high, low)
    var data = bytes("FF01")
    data.add(command, 1)
    data.add(high, 1)
    data.resize(6)
    data.add(low, -2)
    data.add(-self.sum(data, 1, 7) & 0xFF, 1)
    self.port.write(data)
  end

  def set_abc(on) self.send(0x79, on ? 0xA0 : 0, 0) end
  def zero() self.send(0x87, 0, 0) end
  def set_range(ppm) self.send(0x99, 0, ppm) end

  def every_second()
    super(self).every_second()
    if self.wait == 0
      self.send(0x86, 0, 0)
      self.wait = self.INTERVAL
    end
    self.wait -= 1
  end

  def frame_size(buf, at)
    return buf[at] == 0xFF ? 9 : 0
  end

  def frame(buf, at, count)
    if (self.sum(buf, at + 1, 8) & 0xFF) != 0 return false end
    if buf[at + 1] != 0x86 return true end
    if buf[at + 5] == 1 || buf.get(at + 6, -2) == 15000 return true end       # still starting
    self.values["CarbonDioxide"] = buf.get(at + 2, -2)
    self.values["Temperature"] = buf[at + 4] > 0 ? buf[at + 4] - 40 : nil
    self.publish()
    return true
  end
end
