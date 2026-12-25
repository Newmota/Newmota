# Microchip MCP41U83 and MCP42U83 potentiometers with 1024 steps on I2C, written from Microchip's data
# sheets DS20007000 and DS20006961; commands as Tasmota's xdrv_96_mcp41u83.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_command.be first. The SPI2C pin selects I2C; for SPI there is
# spi/mcp41u83_spi.be. Not tested on hardware.
# app.be:       var pot = Mcp41u83()
# Mcp41u83(addr, channel); addr is 0x2C without one, up to 0x2F. An MCP42U83 has two potentiometers:
# Mcp41u83(0x2C, 1) is its second one.
#
#   pot.set_wiper(512)     0 is at B, 1023 at A; false when the chip did not take it
#   pot.wiper()            present position, or nil
#   pot.save(512)          position after a power-on, in the nonvolatile memory; waits for the chip
#   Mcp41Wiper1 512        Tasmota's commands; the number counts the potentiometers in the order of
#                          creation. +20 and -20 move the wiper, + and - by one step.
#   Mcp41NvWiper1 512      as save(); without a value it tells the position and the writes left
#   Mcp41Tcon1 4           sum of the open terminals: 4 A, 2 W, 1 B
#   Mcp41Reset1            restarts the chip: saved position, all terminals connected
#
# OUTPUT
# Power-on, also a power loss of the chip alone: the chip goes to its saved position, 512 from the
#   factory, with all terminals connected. The driver does not change that.
# Start, restart of the ESP, deinit(): nothing is written, the wiper stays.
#
# The nonvolatile memory lasts for 1000 writes. Only save() and Mcp41NvWiper with a new value write
# it. They wait for the end, at most 120 ms, typically 10; the chip takes 100 at most. A reset of an
# MCP42U83 resets both potentiometers.
#
# The chip has no ID. The driver looks whether its registers read as they can, which another device
# may do by chance: create it only for an address where the chip is.

#@ solidify:Mcp41u83
#@ requires:USE_I2C

class Mcp41u83 : I2C_Command
  static var NAME = "MCP41U83", COMMANDS = ["Mcp41Wiper", "Mcp41NvWiper", "Mcp41Tcon", "Mcp41Reset"]

  var channel       # 0, or 1 for the second potentiometer of an MCP42U83

  def init(addr, channel)
    self.channel = channel != nil ? channel : 0
    super(self).init(addr != nil ? addr : 0x2C)
  end

  # An MCP41U83 does not answer for the registers of a second potentiometer.
  def start()
    var status = self.get(0x08)
    return status != nil && status <= 0x7F && self.wiper() != nil
  end

  # Register of 10 bits, or nil. The command byte has the register above three bits, 110 to read
  # and 000 to write.
  def get(reg)
    var value = self.read16(reg << 3 | 6)
    return value != nil && value <= 1023 ? value : nil
  end

  # False when the chip did not take the value.
  def put(reg, value)
    return self.write16(reg << 3, value)
  end

  def wiper() return self.get(0x01 + self.channel) end

  def set_wiper(value)
    return value >= 0 && value <= 1023 && self.put(0x01 + self.channel, value) && self.wiper() == value
  end

  # Waits while the chip writes or loads its nonvolatile memory.
  def ready()
    var until = newmota.millis(120)
    while !newmota.time_reached(until)
      newmota.delay(2)
      var status = self.get(0x08)
      if status != nil && status & 1 == 0 return true end
    end
    return false
  end

  def saved() return self.get(0x03 + self.channel) end

  # Number of times the saved position was written.
  def writes() return self.get(0x15 + 2 * self.channel) end

  def save(value)
    var saved = self.saved()
    return saved == value || saved != nil && value >= 0 && value <= 1023 &&
      self.put(0x03 + self.channel, value) && self.ready() && self.saved() == value
  end

  # Open terminals of this potentiometer.
  def terminals()
    var value = self.get(0x0A)
    return value != nil ? value >> 3 * self.channel & 7 : nil
  end

  def set_terminals(value)
    var all = self.get(0x0A)
    var shift = 3 * self.channel
    return all != nil && self.put(0x0A, all & ~(7 << shift) | value << shift) &&
      self.terminals() == value
  end

  def reset()
    return self.put(0x0D, 0xA5) && self.ready() && self.terminals() == 0 &&
      self.wiper() == self.saved()
  end

  def command(name, payload)
    var value = int(payload)
    if str(value) != payload || value < 0 || value > 1023 value = nil end
    var done = true
    var answer
    if name == "Mcp41Wiper"
      var sign = payload != "" ? payload[0] : ""
      if sign == "+" || sign == "-"
        value = self.wiper()
        if value == nil return newmota.resp_cmnd_failed() end
        var steps = int(payload[1 .. -1])
        if steps <= 0 steps = 1 elif steps > 1023 steps = 1023 end
        value += sign == "+" ? steps : -steps
        value = value < 0 ? 0 : value > 1023 ? 1023 : value
      end
      if value != nil done = self.set_wiper(value) end
      answer = self.wiper()
    elif name == "Mcp41NvWiper"
      var writes = self.writes()
      if value != nil && writes != nil && writes >= 1000 && self.saved() != value
        answer = '"MTP exhausted"'
      else
        if value != nil done = writes != nil && self.save(value) end
        value = self.saved()
        writes = self.writes()
        if value != nil && writes != nil
          var left = writes < 1000 ? 1000 - writes : 0
          answer = "{" + f'"Wiper":{value},"Writes":{writes},"Left":{left}' + "}"
        end
      end
    elif name == "Mcp41Tcon"
      if value != nil && value <= 7 done = self.set_terminals(value) end
      answer = self.terminals()
    else
      done = self.reset()
      answer = '"Done"'
    end
    if !done || answer == nil return newmota.resp_cmnd_failed() end
    newmota.resp_cmnd("{" + f'"{name}{self.number + 1}":{answer}' + "}")
  end
end
