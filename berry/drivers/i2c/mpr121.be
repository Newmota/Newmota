# Freescale MPR121 touch sensor for 12 electrodes on I2C, written from its data sheet, revision 4.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be, i2c_sensor.be and i2c_event.be first. Not tested on hardware.
# app.be:       var pad = Mpr121()
#               newmota.add_driver(pad)
#               pad.on_event = def (event) print(event) end      # {'Button3': 1}; optional
# Mpr121(addr, name, touch, release); address 0x5A to 0x5D, 0x5A by default.
#   name             "MPR121A" for 0x5A to "MPR121D" for 0x5D, as in Tasmota
#   touch, release   how far the measured value has to change for a touch and to come back for its
#                    end; 12 and 6 by default as in Tasmota, less for a thick cover
#
# SENSOR: Button0 to Button11, each 1 while touched. Each change goes to stat/<topic>/RESULT and to
# on_event as well, within about 50 ms. A shorter touch may be missed.
#
# Without an ID the sensor is taken by its two registers that are not 0 after the start. The driver
# resets it then. CCS811, iAQ-Core, MLX90614 and, at 0x5C, BH1750, DHT12 and AM2320 use the same
# addresses. The filter settings are those of Tasmota; its proximity channel, off there too, is not
# available.

#@ solidify:Mpr121
#@ requires:USE_I2C,USE_MQTT,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Mpr121 : I2C_Event
  static var ADDR = 0x5A
  static var NAME = "MPR121"
  static var PREFIX = 2, LAST = "RESULT"
  static var RUN = 0x8C          # 12 electrodes, baseline from the first measurement

  var touch, release
  var touched       # one bit for each electrode
  var polls         # until the next look at the configuration

  def init(addr, name, touch, release)
    if addr == nil addr = self.ADDR end
    self.touch = touch != nil ? touch : 12
    self.release = release != nil ? release : 6
    self.touched = 0
    super(self).init(addr, name != nil ? name : "MPR121" + "ABCD"[addr & 3 ^ 2])
  end

  def fields(sensor)
    var fields = {}
    for i : 0 .. 11
      fields["Button" + str(i)] = sensor.COUNT
    end
    return fields
  end

  def identify()
    var afe = self.wire.read(self.addr, 0x5C, 2)
    var status = self.wire.read(self.addr, 0x01, 1)
    return (afe == 0x1024 || afe == 0x1020) && status != nil && status & 0x60 == 0
  end

  def setup() return self.write8(0x80, 0x63) ? 50 : nil end

  def measure()
    if self.phase == 0
      self.phase = 1
      self.polls = 0
      return self.configure() ? 50 : nil
    end
    var status = self.wire.read(self.addr, 0x00, -2)
    if status == nil || status & 0x8000 != 0 return nil end      # a short circuit stops the sensor
    var changed = (status ^ self.touched) & 0x0FFF
    # After a reset the sensor is stopped, and nothing seems to be touched.
    if (self.polls == 0 || (changed != 0 && status == 0)) &&
      self.wire.read(self.addr, 0x5E, 1) != self.RUN return nil end
    if changed != 0 || self.values.find("Button0") == nil
      self.touched = status & 0x0FFF
      self.show(changed)
    elif self.polls == 0
      self.publish()
    end
    self.polls = self.polls > 0 ? self.polls - 1 : 20
    return 40
  end

  def show(changed)
    for i : 0 .. 11
      self.values["Button" + str(i)] = (self.touched >> i) & 1
    end
    self.publish()
    for i : 0 .. 11
      if changed & (1 << i) self.event({"Button" + str(i): (self.touched >> i) & 1}) end
    end
  end

  # The sensor takes these only while it is stopped, as after its reset.
  def configure()
    var wire = self.wire
    var limits = bytes()
    for i : 0 .. 11
      limits.add(self.touch, 1)
      limits.add(self.release, 1)
    end
    return wire.write_bytes(self.addr, 0x41, limits) &&
      wire.write_bytes(self.addr, 0x2B, bytes("01010E0001050100")) &&  # baseline: rising, falling
      self.write8(0x5D, 0x20) &&                                       # a result every 4 ms
      self.write8(0x5E, self.RUN)
  end
end
