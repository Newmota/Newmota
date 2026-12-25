# Catnip Electronics I2C soil moisture sensor (CHIRP) on I2C, written from the register list and the
# firmware 2.6 its maker publishes.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Chirp())
#               newmota.add_driver(Chirp(0x21, "CHIRP1"))
# Chirp(addr, name); address 0x20 unless another one was stored.
#
# SENSOR: "CHIRP0", every minute:
#   Moisture       capacitance, about 250 in dry air to 700 in water; without a unit
#   Temperature    °C, not on the first model, the Chirp!
#   Darkness       0 to 65535, higher when darker; without a unit. Its LED flashes for that.
#
#   chirp.set_address(0x21)      STORED IN THE SENSOR for good, then a restart of the sensor. The
#                                Chirp! needs its power switched off and on instead.
#
# The sensor is taken when it returns its own address. The question is a write for an output chip at
# the address: PCF8574 takes it for the state of its pins. The native MCP23008 driver uses 0x20 to
# 0x27 as well.
#
# Reading a value starts its next measurement, so each is read twice. The waiting times are those
# of Tasmota, which found the Chirp! to need them.

#@ solidify:Chirp
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Chirp : I2C_Sensor
  static var ADDR = 0x20
  static var NAME = "CHIRP0"
  # Commands in their order, each with the time in ms until the next step. 3 measures light.
  static var STEPS = [0, 0, 5, 5, 3, 4]
  static var ANSWER = 1100
  static var LIGHT = 9000

  def fields(sensor)
    return {"Moisture": sensor.COUNT, "Temperature": sensor.TEMPERATURE, "Darkness": sensor.COUNT}
  end

  def ask(code)
    if !self.command(code) return nil end
    self.pause(20)
    return self.receive(1)
  end

  def identify() return self.ask(0x02) == self.addr end

  def measure()
    var step = self.phase
    # Every step but the first and the one after the light measurement has an answer to fetch.
    if step != 0 && step != 5
      var raw = self.receive(2)
      if raw == nil return nil end
      if step == 2
        self.values["Moisture"] = raw <= 2046 ? raw : nil
      elif step == 4
        self.values["Temperature"] = raw != 0xFFFF ? self.signed(raw, 16) / 10.0 : nil
      elif step == 6
        # Darkness, or no answer after a restart meanwhile. That leaves 0 when asked again.
        if raw == 0xFFFF
          if !self.command(0x04) return nil end
          self.pause(20)
          raw = self.receive(2)
          if raw == nil return nil end
        end
        self.values["Darkness"] = raw != 0 ? raw : nil
        self.publish()
        self.phase = 0
        return raw != 0 ? 45000 : 1000
      end
    end
    self.phase = step + 1
    if !self.command(self.STEPS[step]) return nil end
    return step == 4 ? self.LIGHT : self.ANSWER
  end

  def set_address(addr)
    if self.wire == nil return false end
    var version = self.ask(0x07)
    if !self.write8(0x01, addr) return false end
    # From firmware 2.6 on the address counts only when it comes twice.
    if version != nil && version >= 0x26 && version != 0xFF
      self.pause(5)
      if !self.write8(0x01, addr) return false end
    end
    self.pause(20)
    self.command(0x06)
    self.addr = addr
    self.ready = false
    self.due = newmota.millis(1000)
    return true
  end
end
