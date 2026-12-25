# Broadcom APDS-9960 gesture, color and proximity sensor on I2C, written from its data sheet.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be, i2c_sensor.be and i2c_event.be first. Not tested on hardware.
# app.be:       var hand = Apds9960()
#               newmota.add_driver(hand)
#               hand.on_event = def (event) print(event) end      # {'Left': 1}; optional
# Apds9960(addr, name, mode); the address is always 0x39.
#   mode      1 (default): gestures; 2: gestures with half the gain; 0: color and proximity.
#             hand.set_mode(0) changes it, like Sensor27 in Tasmota
#
# Gestures go to tele/<topic>/SENSOR as {"APDS9960":{"Left":1}} and to on_event about 100 ms after
# the hand is gone: Up, Down, Left, Right, None for an unclear one and Long for a hand that stays
# for 1.5 s. The sensor then rests for 2.5 s, reported in tele/<topic>/RESULT as {"Gesture":"Off"}
# and "On". The names of the directions are Tasmota's; in the data sheet's drawing they are turned
# by half a turn.
#
# SENSOR in mode 0, every second: "APDS9960" with Red, Green, Blue and Proximity (0 to 255, higher
# when nearer) as counts, Illuminance and CCT in K. The last two are rough: a quarter of the counts
# without color filter, and a formula for another sensor; both follow Tasmota and are not in the
# data sheet. Light beyond the range has no value.
#
# The chip is taken by its ID 0xAB, or 0x9C and 0xA8, which only Tasmota knows. TSL2561 and the
# native VEML6070 driver use 0x39 as well.

#@ solidify:Apds9960
#@ requires:USE_I2C,USE_MQTT,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Apds9960 : I2C_Event
  static var ADDR = 0x39
  static var NAME = "APDS9960"
  static var ENABLE = [0x07, 0x4D, 0x4D]       # what runs in each mode
  static var FAINT = 10            # signals up to this are ignored
  static var CHANGE = 50           # how much a direction must change, in %

  var mode
  var began         # time of a gesture's first data, nil without one
  var first         # its first balance up/down and left/right in %, nil without a clear signal
  var last
  var polls         # until the next look at the configuration

  def init(addr, name, mode)
    self.mode = mode != nil ? mode : 1
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Red": sensor.COUNT, "Green": sensor.COUNT, "Blue": sensor.COUNT,
      "Illuminance": sensor.ILLUMINANCE, "CCT": ["K", 0], "Proximity": sensor.COUNT}
  end

  def identify()
    var id = self.wire.read(self.addr, 0x92, 1)
    return id == 0xAB || id == 0x9C || id == 0xA8
  end

  def setup()
    var gain = self.mode == 2 ? 1 : 2                      # 2x or 4x
    self.began = nil
    self.polls = 0
    return self.write8(0x80, 0x00) &&                      # everything off
      self.write8(0x81, 0xDB) &&                           # color: 103 ms
      self.write8(0x83, 0xFF) &&                           # shortest pause
      self.write8(0x8E, self.mode == 0 ? 0x87 : 0x89) &&   # pulses of the LED for the proximity
      self.write8(0x8F, gain << 2 | 1) && self.write8(0x90, 0x01) &&
      self.write8(0xA0, 40) && self.write8(0xA1, 30) &&    # a gesture starts and ends
      self.write8(0xA2, 0x40) && self.write8(0xA3, gain << 5 | 1) &&
      self.write8(0xA6, 0xC9) &&                           # pulses for the gestures
      self.write8(0xAA, 0x00) && self.write8(0xAB, 0x00) &&
      self.write8(0x80, self.ENABLE[self.mode]) ? 500 : nil
  end

  def measure()
    if self.phase == 1                                     # a rest is over
      self.phase = 0
      var wait = self.setup()
      if wait != nil self.send(3, "RESULT", {"Gesture": "On"}) end
      return wait
    end
    if self.polls == 0
      # Off after a reset, or not yet in the mode wanted.
      if self.wire.read(self.addr, 0x80, 1) != self.ENABLE[self.mode] return nil end
      self.polls = 20
    end
    if self.mode == 0
      self.polls = 0
      return self.measure_color()
    end
    self.polls -= 1
    return self.watch()
  end

  # Fetches the data of a gesture, up to 32 sets of four signals since the last call.
  def watch()
    var wire = self.wire
    var status = wire.read(self.addr, 0xAE, 2)             # number of sets, then the status
    if status == nil return nil end
    if status & 0x01 != 0
      var count = status >> 8
      if count > 32 return nil end
      if self.began == nil
        self.began = newmota.millis(1500)
        self.first = nil
      end
      if count > 0
        var data = wire.read_bytes(self.addr, 0xFC, 4 * count)
        if data == nil return nil end
        self.compare(data)
      end
      if newmota.time_reached(self.began)
        if !self.write8(0x80, 0x00) return nil end
        self.phase = 1
        self.event({"Long": 1})
        self.send(3, "RESULT", {"Gesture": "Off"})
        return 2500
      end
    elif self.began != nil
      var active = wire.read(self.addr, 0xAB, 1)
      # Off after a reset: that was not the end of the gesture.
      if active == nil || wire.read(self.addr, 0x80, 1) != self.ENABLE[self.mode] return nil end
      if active & 0x01 == 0
        self.began = nil
        self.event({self.direction(): 1})
      end
    end
    return 40
  end

  def compare(data)
    var at = 0
    while at < data.size()
      var up = data[at]
      var down = data[at + 1]
      var left = data[at + 2]
      var right = data[at + 3]
      if up > self.FAINT && down > self.FAINT && left > self.FAINT && right > self.FAINT
        self.last = [(up - down) * 100 / (up + down), (left - right) * 100 / (left + right)]
        if self.first == nil self.first = self.last end
      end
      at += 4
    end
  end

  def direction()
    if self.first == nil return "None" end
    var vertical = self.last[0] - self.first[0]
    var horizontal = self.last[1] - self.first[1]
    var v = vertical < 0 ? -vertical : vertical
    var h = horizontal < 0 ? -horizontal : horizontal
    if v < self.CHANGE && h < self.CHANGE return "None" end
    if v > h return vertical < 0 ? "Up" : "Down" end
    return horizontal > 0 ? "Right" : "Left"
  end

  def measure_color()
    var data = self.wire.read_bytes(self.addr, 0x93, 10)   # status, 4 colors, proximity
    if data == nil return nil end
    if data[0] & 0x03 != 0x03 return 100 end
    var clear = data.get(1, 2)
    var red = data.get(3, 2)
    var green = data.get(5, 2)
    var blue = data.get(7, 2)
    var valid = data[0] & 0x80 == 0 && clear < 37888
    if !valid self.write8(0xE6, 0) end                     # the bit stays until it is cleared
    self.values["Red"] = valid ? red : nil
    self.values["Green"] = valid ? green : nil
    self.values["Blue"] = valid ? blue : nil
    self.values["Illuminance"] = valid ? clear / 4 : nil
    self.values["CCT"] = valid ? self.temperature(red, green, blue) : nil
    self.values["Proximity"] = data[9]
    self.publish()
    return 1000
  end

  # Color temperature by McCamy's formula from the chromaticity, nil where it does not apply.
  static def temperature(red, green, blue)
    var x = -0.14282 * red + 1.54924 * green - 0.95641 * blue
    var y = -0.32466 * red + 1.57837 * green - 0.73191 * blue
    var z = -0.68202 * red + 0.77073 * green + 0.56332 * blue
    var sum = x + y + z
    if sum <= 0 return nil end
    var below = 0.1858 - y / sum
    if below == 0 return nil end
    var n = (x / sum - 0.3320) / below
    var kelvin = ((449.0 * n + 3525.0) * n + 6823.3) * n + 5520.33
    return kelvin >= 1000 && kelvin <= 20000 ? int(kelvin) : nil
  end

  def set_mode(mode)
    self.mode = mode
    self.clear()
    self.ready = false                                     # set up again
    self.due = newmota.millis()
  end

  # Turns the infrared LED off. Also called when the instance is freed, so only once.
  def deinit()
    if self.sensor == nil || self.wire == nil return end
    self.write8(0x80, 0x00)
    super(self).deinit()
    self.wire = nil
  end
end
