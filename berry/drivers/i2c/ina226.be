# TI INA226 voltage and current sensor on I2C, written from TI's data sheet SBOS547C.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Ina226())
#               newmota.add_driver(Ina226(0x41, "INA226-2", 0.002))
# Ina226(addr, name, shunt, factor)
#   addr    0x40 (default) to 0x4F, set with A0 and A1
#   shunt   shunt resistor in Ω, 0.1 by default, which measures up to 0.8 A
#   factor  of a voltage divider before the VBUS input, 1 by default
#
# SENSOR: "INA226-1", Tasmota's name for address 0x40, with Voltage, Current and Power, every second
# as the mean of 0.56 s.
#
# HTU21, HDC1080, INA219 and others use the same addresses. The driver takes the chip only with its
# manufacturer and die ID.

#@ solidify:Ina226
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ina226 : I2C_Sensor
  static var ADDR = 0x40
  static var NAME = "INA226-1"

  var shunt, factor

  def init(addr, name, shunt, factor)
    self.shunt = shunt != nil ? shunt : 0.1
    self.factor = factor != nil ? factor : 1
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Voltage": sensor.VOLTAGE, "Current": sensor.CURRENT, "Power": sensor.POWER}
  end

  # The die ID first: the manufacturer ID's number resets an HTU21.
  def identify()
    var die = self.wire.read(self.addr, 0xFF, 2)
    return die != nil && die & 0xFFF0 == 0x2260 && self.wire.read(self.addr, 0xFE, 2) == 0x5449
  end

  # Measures all the time, the mean of 256 conversions of 1.1 ms for each input.
  def setup()
    return self.wire.write(self.addr, 0x00, 0x4B27, 2) ? 750 : nil
  end

  def measure()
    var bus = self.wire.read(self.addr, 0x02, 2)
    var drop = self.wire.read(self.addr, 0x01, 2)
    # The setting is another one after a reset, and the results are 0.
    if bus == nil || drop == nil || self.wire.read(self.addr, 0x00, 2) != 0x4B27 return nil end
    drop = self.signed(drop, 16)
    var voltage = bus * 0.00125 * self.factor
    # The current from the voltage across the shunt, so the calibration register is not needed.
    var current = drop > -32768 && drop < 32767 ? drop * 2.5E-06 / self.shunt : nil
    self.values["Voltage"] = voltage
    self.values["Current"] = current
    self.values["Power"] = current != nil ? voltage * current : nil
    self.publish()
    return 1000
  end
end
