# Plantower PMS5003, PMS7003 and PMS3003 particle sensors on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TX goes to rx. Its RX goes to tx, which only set_interval() needs; without it, tx
# is nil. Both pins stay without a function in the template. Supply 5 V, signals 3.3 V.
# Not tested on hardware.
#
# Needs serial_driver.be first.
# autoexec.be:  load("serial_driver.be")  load("pms5003.be")  load("app.be")
# app.be:       var pms = Pms5003(RX_PIN, TX_PIN)    # Pms3003(...) for a PMS3003
#               newmota.add_driver(pms)
#               pms.set_interval(300)                # optional: read every 5 minutes
#
# SENSOR shows Tasmota's fields, as "PMS5003" also for a PMS7003; a third value sets another name.
#   CF1, CF2.5, CF10             µg/m³ of PM1, PM2.5 and PM10, for factory air
#   PM1, PM2.5, PM10             µg/m³ for outside and room air
#   PB0.3, PB0.5, PB1 ... PB10   particles above that size in µm in 0.1 l of air, not on a PMS3003
#
# Frames and commands follow Plantower's data manuals: PMS5003 V2.3, PMS7003 V2.5, PMS3003 V2.5.
# They do not say whether a sleeping sensor accepts the mode command, so start() is repeated
# while no frame arrives.

#@ solidify:Pms5003
#@ solidify:Pms3003
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Pms5003 : Serial_Driver
  static var NAME = "PMS5003"
  static var SIZE = 32           # bytes in a frame
  # Fields in the order of the frame, two bytes each.
  static var FIELDS = ["CF1", "CF2.5", "CF10", "PM1", "PM2.5", "PM10",
                       "PB0.3", "PB0.5", "PB1", "PB2.5", "PB5", "PB10"]
  static var WARM_UP = 30        # seconds from wake-up to stable values
  static var TIMEOUT = 10        # seconds without a frame until the values are dropped

  var sensor, values
  var interval      # seconds between readings, 0 when the sensor measures all the time
  var wait          # seconds until the next reading
  var missed        # seconds since the sensor should have sent a frame
  var can_send

  def init(rx, tx, name)
    import sensor
    super(self).init(rx, tx, 9600)
    self.can_send = tx != nil
    self.values = {}
    var fields = {}
    for field : self.FIELDS
      fields[field] = field[0 .. 1] == "PB" ? sensor.COUNT : sensor.PM
    end
    self.sensor = sensor.add(name != nil ? name : self.NAME, fields)
    self.set_interval(0)
  end

  # Reads every so many seconds and lets fan and laser rest in between, which wear out. Below 60,
  # or without tx, the sensor measures all the time. SENSOR drops values older than an hour.
  def set_interval(seconds)
    self.interval = self.can_send && seconds >= 60 ? seconds : 0
    self.start()
  end

  # Wakes the sensor and selects whether it sends on its own or when asked.
  def start()
    self.missed = 0
    self.wait = self.interval > 0 ? self.WARM_UP : 0
    if self.can_send
      self.send(0xE1, self.interval > 0 ? 0 : 1)
      self.send(0xE4, 1)
    end
  end

  def send(command, value)
    var data = bytes("424D")
    data.add(command, 1)
    data.add(value, -2)
    data.add(self.sum(data, 0, 5), -2)
    self.port.write(data)
  end

  def every_second()
    self.poll()
    if self.wait > 0
      self.wait -= 1
      if self.wait == self.WARM_UP self.send(0xE4, 1) end
      if self.wait > 0 return end
    end
    if self.interval > 0 self.send(0xE2, 0) end
    self.missed += 1
    if self.missed > self.TIMEOUT
      for field : self.FIELDS
        self.values[field] = nil
      end
      self.sensor.set(self.values)
      self.start()
    end
  end

  # The length bytes are not used: the PMS3003 manual gives the value of the longer frame.
  def frame_size(buf, at)
    if buf[at] != 0x42 || (at + 1 < buf.size() && buf[at + 1] != 0x4D) return 0 end
    return self.SIZE
  end

  def frame(buf, at, count)
    if self.sum(buf, at, count - 2) != buf.get(at + count - 2, -2) return false end
    if self.wait > 0 return true end       # still warming up
    at += 4
    for field : self.FIELDS
      self.values[field] = buf.get(at, -2)
      at += 2
    end
    self.sensor.set(self.values)
    self.missed = 0
    if self.interval > 0
      self.send(0xE4, 0)
      self.wait = self.interval - 1
    end
    return true
  end

  def deinit()
    if self.sensor != nil self.sensor.remove() end
    super(self).deinit()
  end
end

class Pms3003 : Pms5003
  static var NAME = "PMS3003"
  static var SIZE = 24
  static var FIELDS = ["CF1", "CF2.5", "CF10", "PM1", "PM2.5", "PM10"]
end
