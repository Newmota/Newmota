# FTLAB GDK101 gamma radiation sensor on I2C, written from FTLAB's application note AN_GDK101 for
# I2C, revision 1.0, and data sheet, version 1.5.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Gdk101())
# Gdk101(addr, name); address 0x18, or 0x19 to 0x1B by the jumpers A0 and A1.
#
# SENSOR: "GDK101", every 10 s:
#   RadiationAvg1Min     µSv/h over 1 minute, from the second minute on
#   RadiationAvg10Min    µSv/h over 10 minutes, once these have passed
#   Status               0 starting, 1 less than 10 minutes, 2 normal
#   Vibration            1 while the sensor is shaken and does not count
# Tasmota also shows the firmware version, here in gdk.firmware, and the measuring time as text.
#
# The driver never resets the sensor, unlike Tasmota, so its averages outlive a restart of the
# device. The sensor is taken when firmware version and status are possible ones; it has no ID.
# MCP9808 uses the same addresses.
#
# The sensor answers late after power-on, in Tasmota's experience after 8 s: it is looked for every
# second for 20 s.

#@ solidify:Gdk101
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Gdk101 : I2C_Sensor
  static var ADDR = 0x18
  static var NAME = "GDK101"

  var asked_addr, asked_name
  var tries         # searches left
  var firmware      # version, as in 0.6
  var minutes       # measuring time

  def init(addr, name)
    self.asked_addr = addr
    self.asked_name = name
    self.tries = 20
    super(self).init(addr, name)
  end

  def every_second()
    if self.wire != nil || self.tries == 0 return end
    self.tries -= 1
    super(self).init(self.asked_addr, self.asked_name)
  end

  def fields(sensor)
    return {"RadiationAvg1Min": ["µSv/h", 2], "RadiationAvg10Min": ["µSv/h", 2],
      "Status": sensor.COUNT, "Vibration": sensor.COUNT}
  end

  static def possible(state)
    return state != nil && state >> 8 <= 2 && state & 0xFF <= 1
  end

  # An answer needs 10 ms.
  def identify()
    if !self.command(0xB4) return false end
    self.pause(10)
    var version = self.receive(2)
    if version == nil || version == 0 || !self.command(0xB0) return false end
    self.pause(10)
    if !self.possible(self.receive(2)) return false end
    self.firmware = (version >> 8) + (version & 0xFF) / 10.0
    return true
  end

  def setup()
    return self.command(0xB0) ? 10 : nil
  end

  # Fetches status, measuring time and both averages, one with each tick.
  def measure()
    if self.phase == 4
      self.phase = 0
      return self.setup()
    end
    var raw = self.receive(2)
    if raw == nil return nil end
    var values = self.values
    var high = raw >> 8
    var low = raw & 0xFF
    if self.phase == 0
      if !self.possible(raw) return nil end
      values["Status"] = high
      values["Vibration"] = low
    elif self.phase == 1
      self.minutes = high
    else
      if low > 99 return nil end
      var status = values["Status"]
      if self.phase == 2
        values["RadiationAvg10Min"] = status == 2 ? high + low / 100.0 : nil
      else
        var valid = status == 2 || (status == 1 && self.minutes > 0)
        values["RadiationAvg1Min"] = valid ? high + low / 100.0 : nil
        self.publish()
        self.phase = 4
        return 9000
      end
    end
    self.phase += 1
    return self.command(0xB0 + self.phase) ? 10 : nil
  end

  def deinit()
    self.tries = 0
    super(self).deinit()
  end
end
