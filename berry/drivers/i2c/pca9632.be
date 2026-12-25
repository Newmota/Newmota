# NXP PCA9632 4-channel 8-bit PWM LED driver on I2C, written from NXP's data sheet; commands as
# Tasmota's xdrv_64_pca9632.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_command.be first. Not tested on hardware.
# app.be:       var leds = Pca9632()
#               newmota.add_driver(leds)
# Pca9632(addr, inverted); addr is 0x60 without one, up to 0x63. The 8-pin version is at 0x62.
#
#   leds.enable(true)          outputs follow the values; false turns all four off, keeps the values
#   leds.set_pwm(0, 128)       channel 0 to 128 of 256; 255 is the most, 99.6 %
#   Driver64 ENABLE    PWM 0 128    PWM 1 ON    DISABLE    INVERT 1    STATUS    RESET
# are Tasmota's. A digit after the word selects the chip in the order of creation: PWM1 0 128 is
# the second one.
#
# OUTPUTS
# Power-on: open, so LEDs between supply and output are off. A transistor at the output needs a
#   resistor that holds it off.
# Start: a chip that ran on during a restart of the ESP keeps its outputs. After a power-on the
#   values are 0 and the outputs off until ENABLE. They are driven both ways: high is on, or low is
#   with inverted = true for LEDs between supply and output.
# Restart or crash of the ESP, and deinit(): nothing is written, the outputs stay.
# Power loss of the chip: found within a second. The polarity comes back, the outputs stay off until
#   ENABLE. A function in leds.on_reset is called with the driver then, and may set them.
# Tasmota sets all values to 0 at every start instead.
#
# INVERT changes the polarity of all outputs at once, also of those that are off; in Tasmota it has
# no effect. ENABLE uses the PWM with 256 steps at 1.56 kHz, not Tasmota's group mode, which has 64
# steps and ends at 92 to 94 %. Tasmota's STATUS is not valid JSON; here it is, without its END.
#
# The chip has no ID; it is taken by its sub-addresses and its All Call address, which nothing may
# have changed. The driver turns All Call off, so that 0x70 is free. The start of Newmota looks for
# SCD30 at 0x61 and for SCD40 at 0x62: take 0x60 or 0x63 where there is a choice.
#
# Not confirmed: whether the search for SCD30 changes the polarity of a running chip at 0x61. The
# driver writes the polarity at its start if it is not the wanted one.

#@ solidify:Pca9632
#@ requires:USE_I2C,USE_BERRY_DRIVERS

class Pca9632 : I2C_Command
  static var NAME = "PCA9632", DRIVER = 64

  var inverted
  var setting       # inverted of the constructor, for RESET
  var lost          # the chip was reset and is not set up again yet
  var on_reset      # function that gets the driver after a reset of the chip, or nil

  def init(addr, inverted)
    self.inverted = bool(inverted)
    self.setting = self.inverted
    self.lost = false
    super(self).init(addr != nil ? addr : 0x60)
  end

  def start()
    return self.identify() && self.setup()
  end

  def identify()
    var ids = bytes("E2E4E8E0")
    for i : 0 .. 3
      if self.read8(0x09 + i) != ids[i] return false end
    end
    return true
  end

  # Driven outputs, on is high unless inverted.
  def polarity()
    return self.inverted ? 0x04 : 0x14
  end

  # Writes only what is not yet as it has to be, so a running chip keeps its outputs.
  def setup()
    var mode = self.read8(0x00)
    var polarity = self.read8(0x01)
    if mode == nil || polarity == nil return false end
    if mode & 0x10 self.lost = true end            # asleep: power-on
    if self.lost && !(self.write8(0x08, 0) && self.clear()) return false end
    if polarity & 0x3F != self.polarity() && !self.write8(0x01, self.polarity()) return false end
    # Awake, All Call and sub-addresses off.
    if mode & 0x1F && !self.write8(0x00, 0) return false end
    self.lost = false
    return true
  end

  # Finds a chip that was reset and sets it up again. False when it does not answer.
  def check()
    var mode = self.read8(0x00)
    if mode == nil return false end
    if mode & 0x1F == 0 && !self.lost return true end
    if !self.identify() || !self.setup() return false end
    log(f"PCA9632: chip at 0x{self.addr:02x} was reset, outputs are off", 2)
    var on_reset = self.on_reset
    if on_reset != nil on_reset(self) end
    return true
  end

  # All values to 0 in one transfer; 0x80 is the auto-increment of the register.
  def clear()
    return self.wire.write(self.addr, 0x82, 0, 4)
  end

  # What the chip has for the channels, bytes, or nil.
  def values()
    return self.wire.read_bytes(self.addr, 0x82, 4)
  end

  # Channel 0 to 3, value 0 to 255.
  def set_pwm(channel, value)
    return channel >= 0 && channel <= 3 && value >= 0 && value <= 255 && self.check() &&
      self.write8(0x02 + channel, value)
  end

  # Lets the outputs follow the values, or turns them off.
  def enable(state)
    return self.check() && self.write8(0x08, state ? 0xAA : 0)
  end

  def set_inverted(state)
    self.inverted = state
    return self.check() && self.write8(0x01, self.polarity())
  end

  # All values 0, polarity as at the start.
  def reset()
    return self.check() && self.clear() && self.set_inverted(self.setting)
  end

  def every_second()
    if self.wire != nil self.check() end
  end

  def state()
    var values = self.values()
    if values == nil return false end
    var text = f'"INVERT":{int(self.inverted)}'
    for i : 0 .. 3 text += f',"PWM{i}":{values[i]}' end
    return text
  end

  def execute(verb, words)
    var count = size(words)
    var value = count > 1 ? int(words[1]) : 0
    if verb == "RESET"
      return self.reset() ? '"RESET":"OK"' : false
    elif verb == "INVERT"
      if count > 1 && !self.set_inverted(value == 1) return false end
      return f'"INVERT":{int(self.inverted)}' + (count > 1 ? ',"Result":"OK"' : "")
    elif verb == "PWM"
      if count < 3 return nil end
      var level = words[2] == "ON" ? 255 : words[2] == "OFF" ? 0 : int(words[2])
      if value < 0 || value > 3 || level < 0 || level > 255 return nil end
      return self.set_pwm(value, level) ? f'"PIN":{value},"PWM":{level}' : false
    elif verb == "ENABLE" || verb == "DISABLE"
      var state = verb == "ENABLE"
      return self.enable(state) ? f'"ENABLE":{state}' : false
    end
  end
end
