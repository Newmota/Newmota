# Adafruit seesaw boards on I2C, written from Adafruit's register guide: the STEMMA soil sensor and
# the I2C QT rotary encoder.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(SeeSoil(0x37))
#               var knob = SeeEnc()
#               newmota.add_driver(knob)
#               knob.on_event = def (steps, pressed) print(steps, pressed) end      # optional
# SeeSoil(addr, name, dry, wet); address 0x36 to 0x39.
#   dry, wet    raw values for 0 and 100 %, 320 and 1020 by default as Tasmota found them
# SeeEnc(addr, name, limit); address 0x36 to 0x3D.
#   limit       end of the counts, 10 by default as in Tasmota
#
# SENSOR: "SeeSoil" with Moisture in % and Temperature every 5 s, the latter that of its processor,
# within a few degrees. "SeeEnc" with Pos from -limit to limit, Pos1 and Pos2 from 0 to limit,
# counting the steps while the knob is released and pressed, and Button. Tasmota's text fields Id
# and Color are left out.
#
# on_event gets the steps since the last call, 0 for the button alone, and 1 while the button is
# pressed, within about 150 ms. Tasmota hands this to its rules and publishes nothing either.
#
#   knob.set_color(0xFF8000)      its LED, 0 for off as at the start
#
# A board is taken by its hardware ID and the function it lists. Each question is a write of one
# byte to register 0 for another chip at the address: MAX17043 uses 0x36 as well.

#@ solidify:Seesaw
#@ solidify:SeeSoil
#@ solidify:SeeEnc
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Seesaw : I2C_Sensor
  static var ADDR = 0x36
  static var MODULE = 0            # what the board must offer, a bit of its options

  # Asks for a register of a module. The board needs up to 5 ms until receive().
  def ask(base, register)
    var wire = self.wire
    wire._begin_transmission(self.addr)
    wire._write(base)
    wire._write(register)
    return wire._end_transmission() == 0
  end

  def tell(base, register, hex)
    return self.wire.write_bytes(self.addr, base, bytes().add(register, 1) .. bytes(hex))
  end

  def identify()
    if !self.ask(0x00, 0x01) return false end
    self.pause(5)
    var id = self.receive(1)
    if id != 0x55 && (id == nil || id < 0x84 || id > 0x89) return false end
    if !self.ask(0x00, 0x03) return false end
    self.pause(5)
    var options = self.receive(4)
    return options != nil && options & (1 << self.MODULE) != 0
  end
end

class SeeSoil : Seesaw
  static var NAME = "SeeSoil"
  static var MODULE = 0x0F

  var dry, wet

  def init(addr, name, dry, wet)
    self.dry = dry != nil ? dry : 320
    self.wet = wet != nil ? wet : 1020
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Moisture": sensor.MOISTURE, "Temperature": sensor.TEMPERATURE}
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.ask(0x0F, 0x10) ? 100 : nil
    elif self.phase == 1
      self.phase = 2
      var raw = self.receive(2)
      if raw == nil || raw == 0 || raw == 0xFFFF return nil end
      var moisture = (raw - self.dry) * 100.0 / (self.wet - self.dry)
      self.values["Moisture"] = moisture < 0 ? 0 : moisture > 100 ? 100 : moisture
      return self.ask(0x00, 0x04) ? 100 : nil
    end
    self.phase = 0
    var raw = self.receive(4)
    if raw == nil return nil end
    var high = (raw >> 16) & 0xFFFF
    var low = raw & 0xFFFF
    if high == 0xFFFF && low == 0xFFFF return nil end      # no answer after a reset
    self.values["Temperature"] = self.signed(high, 16) + low / 65536.0
    self.publish()
    return 5000
  end
end

class SeeEnc : Seesaw
  static var NAME = "SeeEnc"
  static var MODULE = 0x11
  static var START = 0x100000      # position at the start; a reset of the board makes it 0

  var on_event      # function that gets steps and button, or nil
  var limit
  var color
  var painted       # color is what the LED has
  var position      # of the board, to count the steps
  var level         # last answer for the pins
  var pressed       # nil until the first answer
  var pos           # Pos
  var count         # Pos1 and Pos2
  var shown         # when to publish the values again

  def init(addr, name, limit)
    self.limit = limit != nil ? limit : 10
    self.color = 0
    self.pos = 0
    self.count = [0, 0]
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Pos": sensor.COUNT, "Pos1": sensor.COUNT, "Pos2": sensor.COUNT, "Button": sensor.COUNT}
  end

  def every_50ms() self.every_250ms() end

  def setup()
    self.position = self.START
    self.pressed = nil
    # The button, pin 24, is an input with pull-up; the LED at pin 6 has 3 bytes at 800 kHz.
    return self.tell(0x11, 0x30, "00100000") && self.tell(0x01, 0x03, "01000000") &&
      self.tell(0x01, 0x0B, "01000000") && self.tell(0x01, 0x05, "01000000") &&
      self.tell(0x0E, 0x02, "01") && self.tell(0x0E, 0x03, "0003") &&
      self.tell(0x0E, 0x01, "06") && self.paint() && self.ask(0x01, 0x04) ? 40 : nil
  end

  # Asks for pins and position in turn. The position also tells whether the pins were valid.
  def measure()
    var raw = self.receive(4)
    if raw == nil return nil end
    if self.phase == 0
      self.phase = 1
      self.level = raw
      return self.ask(0x11, 0x30) ? 40 : nil
    end
    self.phase = 0
    var steps = raw - self.position
    if steps > 1000 || steps < -1000 return nil end        # the board was reset
    self.position = raw
    var pressed = self.level & 0x1000000 == 0 ? 1 : 0
    var changed = steps != 0 || (self.pressed != nil && pressed != self.pressed)
    if changed || self.pressed == nil
      self.pressed = pressed
      self.turn(steps)
    elif newmota.time_reached(self.shown)
      self.turn(0)                                         # values are dropped after an hour
    end
    if changed && self.on_event != nil
      var on_event = self.on_event
      on_event(steps, pressed)
    end
    if !self.painted && !self.paint() return nil end
    return self.ask(0x01, 0x04) ? 40 : nil
  end

  def turn(steps)
    var limit = self.limit
    var pos = self.pos + steps
    self.pos = pos > limit ? limit : pos < -limit ? -limit : pos
    pos = self.count[self.pressed] + steps
    self.count[self.pressed] = pos > limit ? limit : pos < 0 ? 0 : pos
    self.values["Pos"] = self.pos
    self.values["Pos1"] = self.count[0]
    self.values["Pos2"] = self.count[1]
    self.values["Button"] = self.pressed
    self.publish()
    self.shown = newmota.millis(600000)
  end

  # Another command would replace a question still open, so measure() sends the color.
  def set_color(rgb)
    self.color = rgb
    self.painted = false
  end

  def paint()
    import string
    var rgb = self.color
    self.painted = true
    var data = string.format("0000%02X%02X%02X", rgb >> 8 & 0xFF, rgb >> 16 & 0xFF, rgb & 0xFF)
    return self.tell(0x0E, 0x04, data) && self.tell(0x0E, 0x05, "")
  end
end
