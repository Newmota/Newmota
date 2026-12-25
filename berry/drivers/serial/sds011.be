# Nova Fitness SDS011 and SDS021 particle sensors on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TXD goes to rx. Its RXD goes to tx, which set_interval() and a sensor in query mode
# need; without it, tx is nil. Supply 5 V. The protocol paper calls the signals 5 V TTL: measure TXD
# and use a divider where needed. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var sds = Sds011(RX_PIN, TX_PIN)
#               newmota.add_driver(sds)
#               sds.set_interval(300)                # optional: read every 5 minutes
#
# SENSOR: "SDS0X1" with PM2.5 and PM10 in µg/m³.
#
# Frames follow Nova Fitness' "Laser Dust Sensor Control Protocol V1.3". Reporting mode and working
# period stay in the sensor's memory, so the driver leaves both alone and reads in either mode.

#@ solidify:Sds011
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Sds011 : Serial_Sensor
  static var NAME = "SDS0X1"
  static var WARM_UP = 30        # seconds from wake-up to stable values

  var interval      # seconds between readings, 0 when the sensor measures all the time
  var wait          # seconds until the next reading

  def init(rx, tx, name)
    super(self).init(rx, tx, name)
    self.set_interval(0)
  end

  def fields(sensor)
    return {"PM2.5": sensor.PM, "PM10": sensor.PM}
  end

  # Reads every so many seconds and lets fan and laser rest in between, which wear out. Below 60,
  # or without tx, the sensor measures all the time. SENSOR drops values older than an hour.
  def set_interval(seconds)
    self.interval = self.can_send && seconds >= 60 ? seconds : 0
    self.start()
  end

  def start()
    self.missed = 0
    self.wait = self.interval > 0 ? self.WARM_UP : 0
    if self.can_send self.send(0x06, 1, 1) end
  end

  # 04 asks for a value; 06 01 00 stops fan and laser, 06 01 01 starts them.
  def send(command, set, value)
    var data = bytes("AAB4")
    data.add(command, 1)
    data.add(set, 1)
    data.add(value, 1)
    data.resize(15)
    data.add(0xFFFF, 2)              # any sensor
    data.add(self.sum(data, 2, 15) & 0xFF, 1)
    data.add(0xAB, 1)
    self.port.write(data)
  end

  def every_second()
    self.poll()
    if self.wait > 0
      self.wait -= 1
      if self.wait == self.WARM_UP self.send(0x06, 1, 1) end
      if self.wait > 0 return end
    end
    self.missed += 1
    if self.missed > self.TIMEOUT
      self.clear()
      self.start()
    elif self.can_send && self.missed % 3 == (self.interval > 0 ? 1 : 0)
      self.send(0x04, 0, 0)          # not more often than every 3 s
    end
  end

  def frame_size(buf, at)
    return buf[at] == 0xAA ? 10 : 0
  end

  def frame(buf, at, count)
    if buf[at + 9] != 0xAB || (self.sum(buf, at + 2, 6) & 0xFF) != buf[at + 8] return false end
    if buf[at + 1] != 0xC0 || self.wait > 0 return true end
    self.values["PM2.5"] = buf.get(at + 2, 2) / 10.0
    self.values["PM10"] = buf.get(at + 4, 2) / 10.0
    self.publish()
    if self.interval > 0
      self.send(0x06, 1, 0)
      self.wait = self.interval - 1
    end
    return true
  end
end
