# NXP PCA9685 16-channel 12-bit PWM controller on I2C, written from NXP's data sheet, revision 4;
# commands as Tasmota's xdrv_15_pca9685_v2.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_command.be first. Not tested on hardware.
# app.be:       var pwm = Pca9685(0x41)
#               newmota.add_driver(pwm)
# Pca9685(addr, freq, inverted); addr is 0x40 without one, freq 24 to 1526 Hz.
#
#   pwm.set_pwm(3, 1024)            channel 3 on for 1024 of 4096 parts; 0 is off, 4096 on
#   pwm.pulse(0, 1500)              servo on channel 0 to its middle: a pulse of 1500 us
#   pwm.move(0, pwm.counts(2000), 10)   to 2000 us within 10 tenths of a second
#   pwm.set_pwm(8, 4096)            relay on channel 8 on; 0 off
# Channel 61 is all of them. All return false when the chip did not take it.
#   Driver15 PWM 3 1024    PWM 8 ON    PWMTO 10 0 409    PWMSTOP    PWMF 50    INVERT 1
#   Driver15 INTCLK 250    STATUS    RESET
# are Tasmota's. A digit after the word selects the chip in the order of creation: PWM1 3 1024 is
# the second one.
#
# OUTPUTS
# Power-on: low. A load that is on at low level (inverted = true) is on until the driver starts.
# Start: a chip that ran on during a restart keeps its outputs, and its frequency unless freq is
#   given; a new frequency interrupts them for 1 to 2 ms. After a power-on all channels are off, at
#   50 Hz or freq.
# Restart or crash of the ESP, and deinit(): nothing is written, the outputs stay. Only the OE pin
#   of the chip turns them off without I2C.
# Power loss of the chip: found within a second. Frequency and inversion come back, the channels
#   stay off, as nobody can tell whether a motor or heater may start again. A function in
#   pwm.on_reset is called with the driver then, and may set them.
# Tasmota turns all outputs off at every start instead.
#
# inverted and INVERT exchange on and off in what is written from then on, as in Tasmota.
# A servo moves to its first position at full speed, as nobody knows where it is.
# The internal clock may be some percent off: measure PWMF and correct INTCLK, in 0.1 MHz; it holds
# for the next PWMF. An external clock is not offered; one that is already selected is kept.
#
# The chip has no ID; it is taken by its sub-addresses and its All Call address, which nothing may
# have changed. The driver turns All Call off, so that 0x70 is free. 0x70 itself is refused: every
# PCA9685 answers there after a power-on. Addresses from 0x78 on do not exist in Newmota.
#
# ADDRESS: take 0x41 rather than 0x40. At its start Newmota looks for the HTU21 at 0x40, which
# CHANGES THE PULSE WIDTH OF ALL CHANNELS of a PCA9685 that is running; enter SensorDriver HTU21 0
# once if it has to be 0x40. The searches for SHT3X (0x44, 0x45), SGP30 (0x58), SGP4X
# (0x59) and SCD40 (0x62) change single channels, BH1750 (0x5C) takes the address.
# INA219, INA226, INA3221, HDC1080, HDC2010 and HM330x use 0x40 as well.
#
# Not confirmed: the level of the outputs during that interruption.

#@ solidify:Pca9685
#@ requires:USE_I2C,USE_BERRY_DRIVERS

class Pca9685 : I2C_Command
  static var NAME = "PCA9685", DRIVER = 15, ALL = 61

  var freq          # Hz
  var prescale      # the same as the chip has it
  var clock         # internal clock in 0.1 MHz
  var inverted
  var settings      # freq and inverted of the constructor, for RESET
  var moves         # channel: [from, distance, ticks done, ticks] of a move
  var lost          # the chip was reset and is not set up again yet
  var on_reset      # function that gets the driver after a reset of the chip, or nil

  def init(addr, freq, inverted)
    if freq != nil && (freq < 24 || freq > 1526) raise "value_error", "freq is 24 to 1526" end
    self.freq = freq
    self.inverted = bool(inverted)
    self.settings = [freq, self.inverted]
    self.clock = 250
    self.moves = {}
    self.lost = false
    super(self).init(addr != nil ? addr : 0x40)
  end

  def start()
    return self.addr != 0x70 && self.identify() && self.setup()
  end

  def identify()
    var ids = bytes("E2E4E8E0")
    for i : 0 .. 3
      if self.read8(0x02 + i) != ids[i] return false end
    end
    return true
  end

  # Writes only what is not yet as it has to be, so a running chip keeps its outputs.
  def setup()
    var mode = self.read8(0x00)
    var prescale = self.read8(0xFE)
    if mode == nil || prescale == nil return false end
    if mode & 0x30 == 0x10 self.lost = true end    # asleep without auto-increment: power-on
    # Auto-increment on, All Call and sub-addresses off. Sleep and external clock stay.
    if mode & 0x2F != 0x20 && !self.write8(0x00, mode & 0x50 | 0x20) return false end
    if self.lost && !self.write_channel(self.ALL, 0) return false end
    if self.freq == nil
      if self.lost
        self.freq = 50
      else
        self.prescale = prescale
        self.freq = int(self.clock * 100000 / 4096.0 / (prescale + 1) + 0.5)
      end
    end
    var wanted = self.prescale != nil ? self.prescale : self.prescaler(self.freq)
    if mode & 0x10 || wanted != prescale
      if !self.write_prescale(wanted) return false end
    elif mode & 0x80                               # awake, but the channels still wait
      if !self.write8(0x00, mode & 0x50 | 0xA0) return false end
    end
    self.prescale = wanted
    self.lost = false
    return true
  end

  # Finds a chip that was reset and sets it up again. False when it does not answer.
  def check()
    var mode = self.read8(0x00)
    if mode == nil return false end
    if mode & 0xB0 == 0x20 && !self.lost return true end
    if !self.identify() return false end
    if mode & 0x20 == 0 self.lost = true end
    var reset = self.lost
    if reset self.moves = {} end
    if !self.setup() return false end
    if reset
      log(f"PCA9685: chip at 0x{self.addr:02x} was reset, channels are off", 2)
      var on_reset = self.on_reset
      if on_reset != nil on_reset(self) end
    end
    return true
  end

  def prescaler(freq)
    var value = int(self.clock * 100000 / 4096.0 / freq + 0.5) - 1
    return value < 3 ? 3 : value > 255 ? 255 : value
  end

  # The prescaler can only be written while the chip sleeps. It is woken in any case, and
  # goes on with the present pulse widths.
  def write_prescale(value)
    var mode = self.read8(0x00)
    if mode == nil return false end
    mode &= 0x6F
    var done = self.write8(0x00, mode | 0x10) && self.write8(0xFE, value)
    if !self.write8(0x00, mode) return false end
    var ready = newmota.millis(2)                  # the oscillator needs 0.5 ms
    while !newmota.time_reached(ready) end
    return self.write8(0x00, mode | 0x80) && done
  end

  # 24 to 1526 Hz.
  def set_frequency(freq)
    if freq < 24 || freq > 1526 || !self.check() return false end
    var prescale = self.prescaler(freq)
    if !self.write_prescale(prescale) return false end
    self.freq = freq
    self.prescale = prescale
    return true
  end

  # One transfer, so that the output changes once. Off and on are bits of their own.
  def write_channel(channel, value)
    if self.inverted value = 4096 - value end
    var data = bytes(value == 0 ? "00000010" : value == 4096 ? "00100000" : "0000")
    if size(data) == 2 data.add(value, 2) end
    return self.wire.write_bytes(self.addr, channel == self.ALL ? 0xFA : 0x06 + 4 * channel, data)
  end

  # What the chip has for all channels, a list of 0 to 4096, or nil.
  def values()
    var data = self.wire.read_bytes(self.addr, 0x06, 64)
    if data == nil return nil end
    var values = []
    for i : 0 .. 15
      var on = data.get(4 * i, 2)
      var off = data.get(4 * i + 2, 2)
      var value = off & 0x1000 ? 0 : on & 0x1000 ? 4096 : (off - on) & 0xFFF
      values.push(self.inverted ? 4096 - value : value)
    end
    return values
  end

  static def valid(channel, value)
    return channel >= 0 && channel <= 15 && value >= 0 && value <= 4096
  end

  # Channel 0 to 15 or 61, value 0 to 4096. Ends a move of the channel.
  def set_pwm(channel, value)
    if !self.valid(channel == self.ALL ? 0 : channel, value) || !self.check() return false end
    if channel == self.ALL self.moves = {} else self.moves.remove(channel) end
    return self.write_channel(channel, value)
  end

  # Value for a pulse in microseconds; not limited to 4096.
  def counts(us)
    return int(us * self.clock / 10.0 / (self.prescale + 1) + 0.5)
  end

  # Pulse in microseconds; 0 is off. Must be shorter than a period.
  def pulse(channel, us)
    var value = self.counts(us)
    return value < 4096 && (value > 0 || us == 0) && self.set_pwm(channel, value)
  end

  # Goes evenly from the present to a new value within tenths of a second, in steps of 50 ms.
  # Less than 2 is at once, more than 600 is 600.
  def move(channel, value, tenths)
    if tenths < 2 return channel != self.ALL && self.set_pwm(channel, value) end
    if !self.valid(channel, value) || !self.check() return false end
    var values = self.values()
    if values == nil return false end
    var from = values[channel]
    self.moves[channel] = [from, value - from, 0, (tenths > 600 ? 600 : tenths) * 2]
    return true
  end

  # Ends all moves where they are.
  def stop()
    self.moves = {}
  end

  def every_50ms()
    if size(self.moves) == 0 || self.wire == nil return end
    var rest = {}
    for channel : self.moves.keys()
      var move = self.moves[channel]
      if move[2] < move[3] move[2] += 1 end
      var written = self.write_channel(channel, move[0] + move[1] * move[2] / move[3])
      if !written || move[2] < move[3] rest[channel] = move end
    end
    self.moves = rest
  end

  def every_second()
    if self.wire != nil self.check() end
  end

  # All channels off, frequency and inversion as at the start.
  def reset()
    self.moves = {}
    self.inverted = self.settings[1]
    return self.check() && self.write_channel(self.ALL, 0) &&
      self.set_frequency(self.settings[0] != nil ? self.settings[0] : 50)
  end

  def state()
    var values = self.values()
    if values == nil return false end
    var text = f'"PWM_FREQ":{self.freq},"INVERT":{int(self.inverted)},"INTCLK":{self.clock}'
    for i : 0 .. 15 text += f',"PWM{i}":{values[i]}' end
    return text
  end

  def execute(verb, words)
    var count = size(words)
    var value = count > 1 ? int(words[1]) : 0
    var text
    if verb == "RESET"
      if !self.reset() return false end
      text = '"RESET":"OK"'
    elif verb == "INVERT"
      if count > 1 self.inverted = value == 1 end
      text = f'"INVERT":{int(self.inverted)}' + (count > 1 ? ',"Result":"OK"' : "")
    elif verb == "INTCLK"
      if value > 0 self.clock = value end
      text = f'"INTCLK":{self.clock}' + (value > 0 ? ',"Result":"OK"' : "")
    elif verb == "PWMF"
      var valid = value >= 24 && value <= 1526
      if valid && !self.set_frequency(value) return false end
      text = f'"PWMF":{self.freq}' + (valid ? ',"Result":"OK"' : "")
    elif verb == "PWM"
      if count < 3 return nil end
      var level = words[2] == "ON" ? 4096 : words[2] == "OFF" ? 0 : int(words[2])
      if !self.valid(value == self.ALL ? 0 : value, level) return nil end
      if !self.set_pwm(value, level) return false end
      text = f'"PIN":{value},"PWM":{level}'
    elif verb == "PWMTO"
      if count < 4 || count % 2 != 0 return nil end
      for i : 1 .. count / 2 - 1
        if !self.valid(int(words[2 * i]), int(words[2 * i + 1])) return nil end
      end
      for i : 1 .. count / 2 - 1
        if !self.move(int(words[2 * i]), int(words[2 * i + 1]), value) return false end
      end
      text = '"PWMTO":"OK"'
    elif verb == "PWMSTOP"
      self.stop()
      text = '"PWMSTOP":"OK"'
    else
      return nil
    end
    return text
  end
end
