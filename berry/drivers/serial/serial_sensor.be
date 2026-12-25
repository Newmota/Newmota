# Serial_Sensor: base class for sensors on a UART, on Serial_Driver.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs serial_driver.be first.
#
# class MySensor : Serial_Sensor
#   static var NAME = "MYSENSOR"
#   def fields(sensor) return {"PM2.5": sensor.PM} end
#   def frame_size(buf, at) ... end          # as in Serial_Driver
#   def frame(buf, at, count)
#     self.values["PM2.5"] = buf[at + 2]
#     self.publish()
#     return true
#   end
# end
#
# A sensor that must be asked sends its request in every_second(), after super's.

#@ solidify:Serial_Sensor
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Serial_Sensor : Serial_Driver
  static var BAUD = 9600
  static var TIMEOUT = 10        # seconds without a value until the last ones are dropped

  var sensor, values
  var missed        # seconds since the last value
  var can_send

  def init(rx, tx, name, baud)
    import sensor
    super(self).init(rx, tx, baud != nil ? baud : self.BAUD)
    self.can_send = tx != nil
    self.values = {}
    self.missed = 0
    self.sensor = sensor.add(name != nil ? name : self.NAME, self.fields(sensor))
  end

  def publish()
    self.missed = 0
    self.sensor.set(self.values)
  end

  def clear()
    for field : self.values.keys()
      self.values[field] = nil
    end
    self.publish()
  end

  def every_second()
    self.poll()
    self.missed += 1
    if self.missed > self.TIMEOUT self.clear() end
  end

  def deinit()
    if self.sensor != nil self.sensor.remove() end
    super(self).deinit()
  end
end
