# Maxim DS3502 potentiometer with 128 steps on I2C, written from Maxim's data sheet; command as
# Tasmota's xdrv_61_ds3502.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_command.be first. Not tested on hardware.
# app.be:       var pot = Ds3502()
# Ds3502(addr); addr is 0x28 without one, up to 0x2B.
#
#   pot.set_wiper(64)      0 is at RL, 127 at RH; false when the chip did not take it
#   pot.wiper()            present position, or nil
#   pot.save_initial()     makes the present position the one after a power-on
#   Wiper1 64              Tasmota's command; Wiper2 is the second chip. Without a value it tells
#                          the position.
#
# OUTPUT
# Power-on, also a power loss of the chip alone: the chip goes to its saved position, 64 from the
#   factory. The driver does not change that.
# Start, restart of the ESP, deinit(): nothing is written, the wiper stays.
# Tasmota keeps the position itself and writes it at every start; here save_initial() does it once.
#
# save_initial() writes the EEPROM of the chip, which lasts for 50,000 writes at 70 C: do not call
# it for every change. The chip does not answer for up to 20 ms then, and set_wiper() returns false
# so long. set_wiper() and Wiper never write the EEPROM.
#
# The chip has no ID. The driver looks whether its two registers read as they can, which another
# device may do by chance: create it only for an address where the chip is. HYT uses 0x28; TSL2561,
# TSL2591 and VL53L0X 0x29.

#@ solidify:Ds3502
#@ requires:USE_I2C

class Ds3502 : I2C_Command
  static var NAME = "DS3502", COMMANDS = ["Wiper"]

  def init(addr)
    super(self).init(addr != nil ? addr : 0x28)
  end

  def start()
    var mode = self.read8(0x02)
    return mode != nil && mode & 0x7F == 0 && self.wiper() != nil
  end

  def wiper()
    var value = self.read8(0x00)
    return value != nil && value <= 127 ? value : nil
  end

  # In mode 0x80 a new position goes to the wiper alone, in mode 0 also to the EEPROM. The
  # chip is in mode 0 after a power-on.
  def set_mode(mode)
    var present = self.read8(0x02)
    return present == mode ||
      present != nil && self.write8(0x02, mode) && self.read8(0x02) == mode
  end

  def set_wiper(value)
    return value >= 0 && value <= 127 && self.set_mode(0x80) && self.write8(0x00, value)
  end

  # Leaves mode 0 to the next set_wiper(), as the chip is busy now.
  def save_initial()
    var value = self.wiper()
    return value != nil && self.set_mode(0) && self.write8(0x00, value)
  end

  def command(name, payload)
    var value = int(payload)
    if str(value) == payload && value >= 0 && value <= 127 && !self.set_wiper(value)
      return newmota.resp_cmnd_failed()
    end
    value = self.wiper()
    if value == nil return newmota.resp_cmnd_failed() end
    newmota.resp_cmnd("{" + f'"{name}{self.number + 1}":{value}' + "}")
  end
end
