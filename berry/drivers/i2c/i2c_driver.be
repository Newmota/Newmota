# I2C_Driver: base class for Berry drivers of I2C chips, adapted from Tasmota's
# lib/libesp32/berry_tasmota/src/embedded/i2c_driver.be, source pin
# 065e059243f9859cc4e5f78df1edfd67df559141.
# Copyright (C) Tasmota contributors.
# SPDX-License-Identifier: GPL-3.0-or-later
#
# class MyChip : I2C_Driver  def init() super(self).init("MYCHIP", 0x44) end  end
#
# I2C_Driver(name, addr) takes the first bus where a device answers at addr
# (newmota.wire_scan); `wire` stays nil when none does. name may be a function that gets the
# instance and returns the model name, or nil when the device is not the expected one. A third
# argument, Tasmota's I2CDriver index, is accepted and ignored: Newmota has no such switch.
#
# Every read returns nil when the chip does not answer; Tasmota's reads of 12 bits and more, read_bit()
# and write_bit() raise then.

#@ solidify:I2C_Driver
#@ requires:USE_I2C

class I2C_Driver
  var wire          # bus of the device, nil when it was not found
  var addr          # I2C address
  var name          # model name, for the log

  def init(name_or_detect, addr, i2c_index)
    self.addr = addr
    self.wire = newmota.wire_scan(addr)
    if self.wire
      self.name = type(name_or_detect) == 'function' ? name_or_detect(self) : name_or_detect
      if self.name == nil
        self.wire = nil
      else
        log(f"I2C: {self.name} found at 0x{addr:02x} on bus{self.wire.bus}", 2)
      end
    end
  end

  # Writes an 8-bit register.
  def write8(reg, val)
    return self.wire.write(self.addr, reg, val, 1)
  end
  # Writes a 16-bit register, high byte first.
  def write16(reg, val)
    return self.wire.write(self.addr, reg, val, 2)
  end
  # Writes a 16-bit register, low byte first.
  def write16LE(reg, val)
    return self.write16(reg, ((val & 0xFF) << 8) | ((val & 0xFF00) >> 8))
  end

  # Sets (state true) or clears one bit 0..7 of a register; writes nothing when it cannot be read.
  def write_bit(reg, bit, state)
    if bit < 0 || bit > 7 return end
    var mask = 1 << bit
    var value = self.read8(reg)
    if value == nil return end
    self.write8(reg, state ? value | mask : value & (0xFF - mask))
  end

  # Reads an 8-bit register.
  def read8(reg)
    return self.wire.read(self.addr, reg, 1)
  end
  # Reads 12 bits: reg holds the high 8, the next register the low 4; its upper bits must read 0.
  def read12(reg)
    var buf = self.wire.read_bytes(self.addr, reg, 2)
    return buf != nil ? (buf[0] << 4) + buf[1] : nil
  end
  # Reads 13 bits: reg holds the high 8, the next register the low 5; its upper bits must read 0.
  def read13(reg)
    var buf = self.wire.read_bytes(self.addr, reg, 2)
    return buf != nil ? (buf[0] << 5) + buf[1] : nil
  end
  # Reads 14 bits: reg holds the high 8, the next register the low 6; its upper bits must read 0.
  def read14(reg)
    var buf = self.wire.read_bytes(self.addr, reg, 2)
    return buf != nil ? (buf[0] << 6) + buf[1] : nil
  end
  # Reads 16 bits, high byte first.
  def read16(reg)
    return self.wire.read(self.addr, reg, 2)
  end
  # Reads 16 bits, low byte first.
  def read16LE(reg)
    return self.wire.read(self.addr, reg, -2)
  end
  # Reads 24 bits, high byte first.
  def read24(reg)
    return self.wire.read(self.addr, reg, 3)
  end
  # Reads 32 bits, high byte first.
  def read32(reg)
    return self.wire.read(self.addr, reg, 4)
  end

  # Reads one bit 0..7 of a register.
  def read_bit(reg, bit)
    if bit < 0 || bit > 7 return end
    var value = self.read8(reg)
    return value != nil ? bool(value & (1 << bit)) : nil
  end
end
