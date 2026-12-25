# MAX31855 thermocouple converter on hardware SPI, written from Maxim's data sheet.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# SO goes to SPI MISO and SCK to SPI CLK; CS to an Output Hi pin or a free one with a pull-up.
# Chips other than ESP also need a pin with SPI MOSI, which the converter does not use.
# Not on BK7231N, BK7238 and BK7252, which have no SPI here. Not tested on hardware.
#
# autoexec.be:  load("max31855.be")  load("app.be")
# app.be:       var probe = Max31855(CS_PIN)
#               newmota.add_driver(probe)
#
# A second value selects SPI bus 2, a third one the sensor's name: a second converter needs
# another one, such as "MAX31855-1". The chip converts every 100 ms; SENSOR gets a value each
# second, with Tasmota's fields:
#   Temperature            thermocouple in °C, left out with a fault
#   ReferenceTemperature   chip in °C
#   Error                  0, or the sum of 1 open, 2 short to GND and 4 short to VCC
# Without an answer from the chip all three are left out.
#
# A script can also call probe.read(): [thermocouple, reference junction] in °C, or nil.

#@ solidify:Max31855
#@ requires:USE_BERRY_SPI,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Max31855
  static var ZEROS = bytes("00000000")

  # The cause of the last nil: "open", "short to GND", "short to VCC" or "no chip".
  var port, fault
  var sensor, values
  var frame         # last reply

  def init(cs, bus, name)
    import spi
    import sensor
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "hz": 4000000})
    self.frame = bytes(-4)
    self.values = {}
    self.sensor = sensor.add(name != nil ? name : "MAX31855",
      {"Temperature": sensor.TEMPERATURE, "ReferenceTemperature": sensor.TEMPERATURE,
       "Error": sensor.COUNT})
  end

  def read()
    try
      self.port.transfer(self.ZEROS, self.frame)
    except "io_error"
      self.frame.seti(0, 0, 4)
    end
    var hot = self.frame.geti(0, -2)
    var cold = self.frame.geti(2, -2)
    var error = cold & 7
    # The reserved bits are always 0, the fault bit sums up the three causes, and a line that
    # nothing drives may read as all zeros.
    if (hot & 2) != 0 || (cold & 8) != 0 || (hot & 1) != (error != 0 ? 1 : 0) ||
       (hot == 0 && cold == 0)
      self.fault = "no chip"
      error = nil
    else
      self.fault = error == 0 ? nil : error & 1 ? "open" : error & 2 ? "short to GND" : "short to VCC"
    end
    var reference = error != nil ? (cold >> 4) * 0.0625 : nil
    var temperature = error == 0 ? (hot >> 2) * 0.25 : nil
    self.values["Temperature"] = temperature
    self.values["ReferenceTemperature"] = reference
    self.values["Error"] = error
    return error == 0 ? [temperature, reference] : nil
  end

  def every_second()
    self.read()
    self.sensor.set(self.values)
  end

  def deinit()
    if self.sensor != nil self.sensor.remove() end
    if self.port != nil self.port.close() end
  end
end
