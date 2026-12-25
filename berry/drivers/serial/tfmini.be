# Benewake TFmini Plus distance sensor (LiDAR) on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TXD goes to rx, its RXD to tx, which only a sensor with frame rate 0 needs; without
# it, tx is nil. Supply 5 V, signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var tof = TfminiPlus(RX_PIN, TX_PIN)
#               newmota.add_driver(tof)
#
# A fourth value sets the baud rate, 9600 for a sensor that was set up for Tasmota.
#
# SENSOR: "TFminiPlus" with Distance in m, where Tasmota has cm, SignalStrength and ChipTemperature
# in °C. Distance has no value when the signal is too weak or too strong.
#
# tof.set_triggered() makes the sensor measure once a second instead of 100 times, which saves work
# here and current there. It writes the sensor's flash, so it runs only when called.
#
# Frames and commands follow Benewake's "TFmini Plus" product manual A01.

#@ solidify:TfminiPlus
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class TfminiPlus : Serial_Sensor
  static var NAME = "TFminiPlus"
  static var BAUD = 115200

  var frames        # frames since the last second

  def init(rx, tx, name, baud)
    self.frames = 0
    super(self).init(rx, tx, name, baud)
  end

  def fields(sensor)
    return {"Distance": sensor.DISTANCE, "SignalStrength": sensor.COUNT,
            "ChipTemperature": sensor.TEMPERATURE}
  end

  # Frame rate 0, then save.
  def set_triggered()
    self.port.write(bytes("5A0603000063"))
    self.port.write(bytes("5A04116F"))
  end

  # Of a sensor that sends all the time, the receive buffer holds the first 28 frames of a second;
  # the last of them counts.
  def every_second()
    self.frames = 0
    super(self).every_second()
    if self.frames > 0 self.publish() end
    if self.can_send && self.frames < 2 self.port.write(bytes("5A040462")) end
  end

  def frame_size(buf, at)
    if buf[at] != 0x59 || (at + 1 < buf.size() && buf[at + 1] != 0x59) return 0 end
    return 9
  end

  def frame(buf, at, count)
    if (self.sum(buf, at, 8) & 0xFF) != buf[at + 8] return false end
    var strength = buf.get(at + 4, 2)
    var valid = strength >= 100 && strength != 65535
    self.values["Distance"] = valid ? buf.get(at + 2, 2) / 100.0 : nil
    self.values["SignalStrength"] = strength
    self.values["ChipTemperature"] = buf.get(at + 6, 2) / 8.0 - 256
    self.frames += 1
    return true
  end
end
