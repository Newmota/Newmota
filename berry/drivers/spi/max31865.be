# MAX31865 converter for platinum resistance thermometers (PT100, PT1000) on hardware SPI, written
# from Maxim's data sheet; fields as Tasmota's xsns_47_max31865.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# SDO goes to SPI MISO, SDI to SPI MOSI and SCLK to SPI CLK; CS to an Output Hi pin or a free one with
# a pull-up. DRDY stays open. Not on BK7231N, BK7238 and BK7252, which have no SPI here. Not tested
# on hardware.
#
# autoexec.be:  load("max31865.be")  load("app.be")
# app.be:       var probe = Max31865(CS_PIN)
#               newmota.add_driver(probe)
#
# Max31865(cs, bus, name, wires, nominal, reference, hz):
#   bus         SPI bus, 1 without one
#   name        "MAX31865-0" without one, as Tasmota's first; a second converter needs another one
#   wires       2 without one; 3 sets the chip to 3 wires, 2 and 4 are the same for it
#   nominal     Ohm at 0 °C, 100 without one; 1000 for a PT1000
#   reference   Ohm of the reference resistor, 430 without one; 4300 on most PT1000 boards
#   hz          mains frequency for the filter, 60 without one as in Tasmota, or 50
#
# SENSOR gets a value each second:
#   Temperature   °C after IEC 60751, also below 0; left out with a fault
#   Resistance    Ohm, left out with a fault
#   Error         0, or the fault register: the sum of 128 resistance above and 64 below what the
#                 thermometer has between -200 and 850 °C, 32 REFIN- too high, 16 REFIN- and 8 RTDIN-
#                 too low, both with FORCE- open, and 4 voltage outside the supply. An open
#                 thermometer sets 128, a short 64.
# Without an answer from the chip all three are left out.
#
# Four ticks of 250 ms make one measurement; the longest wait, the conversion, takes up to 66 ms.
# The bias voltage stays on, as in Tasmota.

#@ solidify:Max31865
#@ requires:USE_BERRY_SPI,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Max31865
  static var READ = bytes("000000000000000000")       # address 0 and eight registers

  var port, sensor, values
  var frame         # last reply
  var config        # configuration register between two actions
  var limits        # write of the fault thresholds
  var nominal, reference
  var step          # of the measurement, 0 to 3

  def init(cs, bus, name, wires, nominal, reference, hz)
    import spi
    import sensor
    self.nominal = nominal != nil ? nominal : 100
    self.reference = reference != nil ? reference : 430
    self.config = 0x80 | (wires == 3 ? 0x10 : 0) | (hz == 50 ? 1 : 0)
    # Relative resistance just outside of -200 to 850 °C, where it is 0.1852 to 3.9048.
    self.limits = bytes("83")
    self.limits.add(self.code(3.91) << 1, -2)
    self.limits.add(self.code(0.18) << 1, -2)
    self.frame = bytes(-9)
    self.step = 0
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "mode": 1})        # 1 MHz
    self.values = {}
    self.sensor = sensor.add(name != nil ? name : "MAX31865-0",
      {"Temperature": sensor.TEMPERATURE, "Resistance": ["Ω", 2], "Error": sensor.COUNT})
  end

  # Value of the converter for a relative resistance, 32767 at most.
  def code(ratio)
    var value = int(ratio * self.nominal / self.reference * 32768)
    return value < 32767 ? value : 32767
  end

  def every_250ms()
    var step = self.step
    self.step = step < 3 ? step + 1 : 0
    try
      if step == 0
        self.measure()
        self.port.write(self.limits)
        self.set_config(0x02)               # clears the faults
      elif self.fetch(step == 2 ? 0x08 : 0)
        # Looks for faults with FORCE- closed, then with FORCE- open; then one conversion.
        self.set_config(step == 1 ? 0x08 : step == 2 ? 0x0C : 0x20)
      else                                  # no chip, or it was reset meanwhile
        self.step = 0
      end
    except "io_error"
      self.values["Temperature"] = nil
      self.values["Resistance"] = nil
      self.values["Error"] = nil
      self.sensor.set(self.values)
    end
  end

  def set_config(action)
    self.port.write(bytes("80").add(self.config | action, 1))
  end

  # Reads all registers; true when the chip is there and has its configuration.
  def fetch(action)
    self.port.transfer(self.READ, self.frame)
    return self.frame[1] == self.config | action
  end

  # Publishes the last conversion.
  def measure()
    var there = self.fetch(0)
    var error = there ? self.frame[8] : nil
    var ohm = error == 0 ? (self.frame.get(2, -2) >> 1) * self.reference / 32768.0 : nil
    self.values["Temperature"] = ohm != nil ? self.temperature(ohm) : nil
    self.values["Resistance"] = ohm
    self.values["Error"] = error
    self.sensor.set(self.values)
  end

  # °C of a resistance. IEC 60751: R / R0 = 1 + A t + B t^2 + C (t - 100) t^3, with C for t < 0 only.
  def temperature(ohm)
    import math
    var a = 3.9083e-3
    var b = -5.775e-7
    var ratio = ohm * 1.0 / self.nominal
    var rest = ratio
    var t
    for i : 1 .. 4                          # the part with C is small: each round corrects it
      t = 2 * (rest - 1) / (a + math.sqrt(a * a - 4 * b * (1 - rest)))
      if t >= 0 break end
      rest = ratio + 4.18301e-12 * (t - 100) * t * t * t
    end
    return t
  end

  def deinit()
    if self.sensor != nil self.sensor.remove() end
    if self.port != nil self.port.close() end
  end
end
