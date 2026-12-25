# Hydreon RG-15 optical rain gauge on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# RS232 OUT (J2 pin 4) goes to rx, RS232 IN (J2 pin 5) to tx; both have 3.3 V. Not tested on
# hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var rain = Rg15(RX_PIN, TX_PIN)
#               newmota.add_driver(rain)
#
# SENSOR: "RG15" with Active (since the last reading), Event and Total in mm, FlowRate in mm/h.
# Readings in inches are converted, so the DIP switches of the gauge may stay as they are.
#
# rain.command("O") sends one of the gauge's letters: O sets the total to 0, K restarts it, H and L
# set the resolution, M and I the unit, S goes back to the switches.
#
# Commands and lines follow Hydreon's RG-15 manual for software 1.000. It does not say whether the
# gauge keeps H, L, M, I, S, P and C, so the driver never sends them on its own. The lines have no
# checksum; one that is not complete is ignored.

#@ solidify:Rg15
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Rg15 : Serial_Sensor
  static var NAME = "RG15"
  static var TIMEOUT = 130
  static var INTERVAL = 60       # seconds between readings
  static var LABELS = ["Acc", "EventAcc", "TotalAcc", "RInt"]
  static var FIELDS = ["Active", "Event", "Total", "FlowRate"]

  var wait          # seconds until the next reading

  def init(rx, tx, name)
    super(self).init(rx, tx, name)
    self.wait = 0
  end

  def fields(sensor)
    return {"Active": ["mm", 2], "Event": ["mm", 2], "Total": ["mm", 2], "FlowRate": ["mm/h", 2]}
  end

  def command(letter)
    self.port.write(bytes().fromstring(letter + "\r\n"))
  end

  def every_second()
    super(self).every_second()
    if self.wait == 0
      self.command("R")
      self.wait = self.INTERVAL
    end
    self.wait -= 1
  end

  def frame_size(buf, at)
    return self.line_size(buf, at)
  end

  # "Acc  0.01 mm, EventAcc  2.07 mm, TotalAcc 54.85 mm, RInt  2.89 mmph", or in and iph. The gauge
  # pads numbers with a space to five characters.
  def frame(buf, at, count)
    import string
    if buf[at] != 0x41 return true end
    var line = string.replace(buf[at .. at + count - 2].asstring(), "  ", " ")
    var parts = string.split(line, ", ")
    if parts.size() != 4 return true end
    var read = []
    for i : 0 .. 3
      var words = string.split(parts[i], " ")
      if words.size() != 3 || words[0] != self.LABELS[i] return true end
      read.push(real(words[1]) * (words[2][0] == "i" ? 25.4 : 1))
    end
    for i : 0 .. 3
      self.values[self.FIELDS[i]] = read[i]
    end
    self.publish()
    return true
  end
end
