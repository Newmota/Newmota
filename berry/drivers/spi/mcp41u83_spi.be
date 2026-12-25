# Microchip MCP41U83 and MCP42U83 potentiometers with 1024 steps on hardware SPI, written from
# Microchip's data sheets DS20007000 and DS20006961.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be, i2c_command.be and mcp41u83.be from the i2c folder first; methods, commands,
# outputs and the memory are described there. Not on BK7231N, BK7238 and BK7252, which have no SPI
# here. Not tested on hardware.
#
# SDI goes to SPI MOSI, SDO to SPI MISO and SCK to SPI CLK, the SPI2C pin to GND; CS to an Output Hi
# pin or a free one with a pull-up. One chip per CS, no daisy chain.
#
# app.be:       var pot = Mcp41u83Spi(CS_PIN)
#               var second = Mcp41u83Spi(pot)      # second potentiometer of an MCP42U83
# Mcp41u83Spi(cs, bus); bus is 1 without one. deinit() of the first one also ends the second.

#@ solidify:Mcp41u83Spi
#@ requires:USE_I2C,USE_BERRY_SPI

class Mcp41u83Spi : Mcp41u83
  var port, tx, rx

  def init(cs, bus)
    import spi
    self.tx = bytes(-3)
    self.rx = bytes(-3)
    if type(cs) == "instance"
      self.channel = 1
      self.port = cs.port
    else
      self.channel = 0
      self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "hz": 4000000})
    end
    if self.start()
      self.wire = self.port                 # as on I2C: nil without a chip
      log(f"SPI: {self.NAME} found", 2)
      self.add_commands()
    elif self.channel == 0
      self.port.close()
    end
  end

  # Whether the chip is there; also clears its error bit, which blocks every write until STATUS is
  # read. A read of the write-only register RESET counts as an error and changes nothing, and a line
  # that nothing drives does not show that. An MCP41U83 has an error for the second wiper.
  def start()
    self.get(0x0D)
    var status = self.get(0x08)
    if status == nil || status & 0x390 != 0x10 || self.wiper() == nil return false end
    status = self.get(0x08)
    return status != nil && status & 0x390 == 0
  end

  def exchange(command, value)
    self.tx[0] = command
    self.tx.set(1, value, -2)
    try
      self.port.transfer(self.tx, self.rx)
      return self.rx.get(1, -2)
    except "io_error"
    end
  end

  def get(reg)
    var value = self.exchange(reg << 3 | 6, 0)
    return value != nil && value <= 1023 ? value : nil
  end

  # Whether it was taken shows when the caller reads the register.
  def put(reg, value)
    return self.start() && self.exchange(reg << 3, value) != nil
  end

  def command(name, payload)
    if self.start() super(self).command(name, payload) else newmota.resp_cmnd_failed() end
  end

  def deinit()
    super(self).deinit()
    if self.channel == 0 && self.port != nil self.port.close() end
  end
end
