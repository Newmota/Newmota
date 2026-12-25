# MAX31855 thermocouple converter on hardware SPI, written from Maxim's data sheet.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# SO goes to SPI MISO and SCK to SPI CLK; CS to an Output Hi pin or a free one with a pull-up.
# Chips other than ESP also need a pin with SPI MOSI, which the converter does not use.
#
# autoexec.be:  load("max31855.be")  load("app.be")
# app.be:       var probe = Max31855(CS_PIN)
#               print(probe.read())    # [thermocouple, reference junction] in °C, or nil
#
# A second value selects SPI bus 2. The chip converts every 100 ms.

#@ solidify:Max31855
#@ requires:USE_BERRY_SPI

class Max31855
  # The cause of the last nil: "open", "short to GND", "short to VCC" or "no chip".
  var port, fault

  def init(cs, bus)
    import spi
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "hz": 4000000})
  end

  def read()
    var raw = self.port.read(bytes(), 4)
    var hot = raw.geti(0, -2)
    var cold = raw.geti(2, -2)
    # The reserved bits are always 0, and a line that nothing drives may read as all zeros.
    if hot & 2 || cold & 8 || (hot == 0 && cold == 0)
      self.fault = "no chip"
    elif hot & 1
      self.fault = cold & 1 ? "open" : cold & 2 ? "short to GND" : "short to VCC"
    else
      self.fault = nil
      return [(hot >> 2) * 0.25, (cold >> 4) * 0.0625]
    end
    return nil
  end

  def deinit()
    if self.port != nil self.port.close() end
  end
end
