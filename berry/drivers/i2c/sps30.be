# Sensirion SPS30 particle sensor on I2C, written from Sensirion's data sheet, version 2.0.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware. Supply 5 V, signals 3.3 V,
# SEL to GND.
# app.be:       var sps = Sps30()
#               newmota.add_driver(sps)
# Sps30(addr, name); the address is always 0x69.
#
# SENSOR: "SPS30", every 10 s from 30 s after the start on:
#   PM1_0, PM2_5, PM4_0, PM10                      µg/m³
#   NCPM0_5, NCPM1_0, NCPM2_5, NCPM4_0, NCPM10     particles up to that size in µm, #/cm³
#   TYPSIZ                                         typical particle size in µm
# There is no value while the fan cleans itself or the sensor reports a broken fan or laser.
#
#   sps.stop() / sps.start()     fan and laser off and on; deinit() stops them, too
#   sps.clean()                  fan at full speed for 10 s
#   sps.set_cleaning(604800)     seconds between automatic cleanings, STORED IN THE SENSOR for good;
#                                0 switches them off, a week is the default
# While it runs all the time the sensor cleans itself. One that is switched off more often than once
# a week needs clean(), which Tasmota calls every 168 hours of operation.
#
# The sensor is taken by its product type. MPU6050 and the native SEN5x use the same address.

#@ solidify:Sps30
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Sps30 : I2C_Sensor
  static var ADDR = 0x69
  static var NAME = "SPS30"
  # Fields in the order of the answer.
  static var FIELDS = ["PM1_0", "PM2_5", "PM4_0", "PM10", "NCPM0_5", "NCPM1_0", "NCPM2_5",
                       "NCPM4_0", "NCPM10", "TYPSIZ"]
  static var WARM_UP = 30        # seconds until the values are stable, in clean air

  var on            # the sensor shall measure
  var missing       # reads in a row without a new measurement

  def init(addr, name)
    self.on = true
    super(self).init(addr, name)
  end

  def fields(sensor)
    var fields = {}
    for field : self.FIELDS
      fields[field] = field[0 .. 1] == "PM" ? sensor.PM : ["#/cm³", 2]
    end
    fields["TYPSIZ"] = ["µm", 2]
    return fields
  end

  def fetch(code, count)
    return self.send_words(code) ? self.receive_words(count) : nil
  end

  def identify()
    var product = self.fetch(0xD002, 4)
    return product != nil && product.asstring() == "00080000"
  end

  # The sensor may still measure in another format and starts only when stopped.
  def setup()
    self.missing = 0
    self.send_words(0x0104)
    return 50
  end

  def measure()
    if self.phase == 0
      if !self.on return 1000 end
      self.phase = 1
      return self.send_words(0x0010, [0x0300]) ? self.WARM_UP * 1000 : nil
    end
    var state = self.fetch(0x0202, 1)
    if state == nil return nil end
    if state[1] != 1
      # A new measurement comes every second, but none while the fan cleans itself or after a reset.
      self.clear()
      self.missing += 1
      return self.missing < 12 ? 1000 : nil
    end
    self.missing = 0
    state = self.fetch(0xD206, 2)                  # fails before firmware 2.2
    if state != nil && state[3] & 0x30 != 0
      self.clear()
      return 10000
    end
    var data = self.fetch(0x0300, 20)
    if data == nil return nil end
    var at = 0
    for field : self.FIELDS
      self.values[field] = data.getfloat(at, true)
      at += 4
    end
    self.publish()
    return 10000
  end

  def start()
    if self.wire == nil return end
    self.on = true
    self.ready = false
    self.due = newmota.millis()
  end

  def stop()
    if self.wire == nil return end
    self.on = false
    self.phase = 0
    self.send_words(0x0104)
    self.clear()
  end

  def clean() return self.wire != nil && self.send_words(0x5607) end

  def set_cleaning(seconds)
    return self.wire != nil &&
      self.send_words(0x8004, [(seconds >> 16) & 0xFFFF, seconds & 0xFFFF])
  end

  # Berry calls deinit() again when it frees the instance. Another one may use the sensor by then.
  def deinit()
    if self.sensor == nil || self.wire == nil return end
    self.stop()
    self.pause(20)                                 # the time it takes to stop
    self.wire = nil
    super(self).deinit()
  end
end
