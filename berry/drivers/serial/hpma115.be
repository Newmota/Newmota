# Honeywell HPMA115S0 and HPMA115C0 particle sensors on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The sensor's TX goes to rx. Its RX goes to tx, which only a sensor that was stopped needs;
# without it, tx is nil. Supply 5 V, signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var hpma = Hpma115(RX_PIN, TX_PIN)   # Hpma115C0(...) for the compact version
#               newmota.add_driver(hpma)
#
# SENSOR: "HPMA" with PM2.5 and PM10 in µg/m³, the compact version also PM1 and PM4.
#
# Frames and commands follow Honeywell's HPM Series data sheet 32322550. The sensor sends a frame
# each second on its own; only when none arrives is it told to measure and to send.

#@ solidify:Hpma115
#@ solidify:Hpma115C0
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hpma115 : Serial_Sensor
  static var NAME = "HPMA"
  static var FIELDS = {"PM2.5": 6, "PM10": 8}        # places in the frame

  def fields(sensor)
    var fields = {}
    for field : self.FIELDS.keys()
      fields[field] = sensor.PM
    end
    return fields
  end

  def every_second()
    super(self).every_second()
    if self.can_send && self.missed == 3
      self.port.write(bytes("68010196"))             # measure
      self.port.write(bytes("68014057"))             # send on its own
    end
  end

  def frame_size(buf, at)
    if buf[at] != 0x42 || (at + 1 < buf.size() && buf[at + 1] != 0x4D) return 0 end
    return 32
  end

  def frame(buf, at, count)
    if self.sum(buf, at, 30) != buf.get(at + 30, -2) return false end
    for field : self.FIELDS.keys()
      self.values[field] = buf.get(at + self.FIELDS[field], -2)
    end
    self.publish()
    return true
  end
end

class Hpma115C0 : Hpma115
  static var FIELDS = {"PM1": 4, "PM2.5": 6, "PM4": 8, "PM10": 10}
end
