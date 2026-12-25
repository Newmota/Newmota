# Plantower PMSA003I and Seeed HM3301 (HM330X) particle sensors on I2C, written from Plantower's
# data manual V2.6 and Seeed's data sheet of 2018.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware. Supply 5 V, signals 3.3 V.
# app.be:       newmota.add_driver(Pmsa003i())           # or Hm330x()
#               var pm = Hm330x(nil, nil, SET_PIN)       # SET wired to a GPIO
#               newmota.add_driver(pm)
#               pm.set_interval(300)                     # read every 5 minutes, sleep in between
# Pmsa003i(addr, name, set_pin), always at 0x12; Hm330x(addr, name, set_pin), always at 0x40.
#
# SENSOR: "PMSA003I" or "HM330X", every second from 30 s after the start on:
#   CF1, CF2.5, CF10             µg/m³ of PM1, PM2.5 and PM10, for factory air
#   PM1, PM2.5, PM10             µg/m³ for outside and room air
#   PB0.3, PB0.5, PB1 ... PB10   particles above that size in µm, in 0.1 l of air as #/dL; the
#                                HM330X in 1 l as #/L
#
# Neither sensor has an ID: creating the driver says that it is at the address. HTU21, HDC1080,
# INA219, INA226 and others use 0x40 as well. The driver writes one byte to the HM330X, 0x88, which
# ends its UART mode, and nothing to the PMSA003I. deinit() puts a sensor with a SET pin to sleep.
#
# Not confirmed: how long a sensor needs after sleep until it answers, and whether the HM330X, which
# is specified for 100 to 400 kHz, accepts Newmota's slower bus. The PMSA003I's error code has no
# published meaning and is not used.

#@ solidify:Pmsa003i
#@ solidify:Hm330x
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Pmsa003i : I2C_Sensor
  static var ADDR = 0x12
  static var NAME = "PMSA003I"
  # Fields in the order of the frame, two bytes each.
  static var FIELDS = ["CF1", "CF2.5", "CF10", "PM1", "PM2.5", "PM10",
                       "PB0.3", "PB0.5", "PB1", "PB2.5", "PB5", "PB10"]
  static var PARTICLES = ["#/dL", 0]           # unit and decimals
  static var WARM_UP = 30        # seconds until the air flow is stable

  var set_pin
  var interval      # seconds between readings, 0 when the sensor measures all the time
  var bad           # damaged frames in a row

  def init(addr, name, set_pin)
    self.set_pin = set_pin
    self.interval = 0
    if set_pin != nil
      import gpio
      gpio.pin_mode(set_pin, gpio.OUTPUT)
      self.wake(true)
      # Give a sensor that slept the time to answer.
      if addr == nil addr = self.ADDR end
      var until = newmota.millis(500)
      while newmota.wire_scan(addr) == nil && !newmota.time_reached(until) end
    end
    super(self).init(addr, name)
  end

  def fields(sensor)
    var fields = {}
    for field : self.FIELDS
      fields[field] = field[0 .. 1] == "PB" ? self.PARTICLES : sensor.PM
    end
    return fields
  end

  def identify() return true end

  def wake(on)
    import gpio
    gpio.digital_write(self.set_pin, on ? 1 : 0)
  end

  # Reads every so many seconds and lets fan and laser rest in between, which wear out. Below 60,
  # or without a SET pin, the sensor measures all the time. SENSOR drops values older than an hour.
  def set_interval(seconds)
    if self.wire == nil return end
    self.interval = self.set_pin != nil && seconds >= 60 ? seconds : 0
    if self.set_pin != nil self.wake(true) end
    self.ready = false
    self.due = newmota.millis()
  end

  def setup()
    self.bad = 0
    return self.start() ? self.WARM_UP * 1000 : nil
  end

  def measure()
    if self.phase == 1
      self.wake(true)
      self.phase = 2
      return self.WARM_UP * 1000
    end
    if self.phase == 2 && !self.start() return nil end
    self.phase = 0
    var buf = self.frame()
    if buf == nil return nil end
    if !self.check(buf)
      # The sensor may have renewed the frame meanwhile. More than that needs a new start.
      self.clear()
      self.bad += 1
      return self.bad < 3 ? 1000 : nil
    end
    self.bad = 0
    var at = 4
    for field : self.FIELDS
      self.values[field] = buf.get(at, -2)
      at += 2
    end
    self.publish()
    if self.interval == 0 return 1000 end
    self.wake(false)
    self.phase = 1
    return (self.interval - self.WARM_UP) * 1000
  end

  static def sum(buf, count)
    var sum = 0
    for i : 0 .. count - 1
      sum += buf[i]
    end
    return sum
  end

  def start() return self.wire.detect(self.addr) end

  def frame() return self.wire.read_bytes(self.addr, 0, 32) end

  def check(buf)
    return buf.get(0, -2) == 0x424D && self.sum(buf, 30) == buf.get(30, -2)
  end

  # Berry calls deinit() again when it frees the instance. Another one may use the sensor by then.
  def deinit()
    if self.sensor == nil || self.wire == nil return end
    if self.set_pin != nil self.wake(false) end
    self.wire = nil
    super(self).deinit()
  end
end

class Hm330x : Pmsa003i
  static var ADDR = 0x40
  static var NAME = "HM330X"
  static var PARTICLES = ["#/L", 0]

  def start() return self.command(0x88) end

  # The frame comes without a register number.
  def frame()
    if self.wire._request_from(self.addr, 29) != 29 return nil end
    var buf = bytes(-29)
    for i : 0 .. 28
      buf[i] = self.wire._read()
    end
    return buf
  end

  # Zeros alone would have the right sum.
  def check(buf)
    var sum = self.sum(buf, 28)
    return sum != 0 && sum & 0xFF == buf[28]
  end
end
