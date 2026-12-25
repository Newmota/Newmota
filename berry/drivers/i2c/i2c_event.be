# I2C_Event: base class for I2C sensors that report events, on I2C_Sensor.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first.
#
# A touch or a gesture is an event. event() publishes it as Tasmota does and hands it to on_event,
# which a script may set:
#
# pad.on_event = def (event) print(event) end
#
# measure() may ask to be called again after 50 ms at the earliest, not 250 ms.

#@ solidify:I2C_Event
#@ requires:USE_I2C,USE_MQTT,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class I2C_Event : I2C_Sensor
  static var PREFIX = 3, LAST = "SENSOR"       # tele/<topic>/SENSOR; see send()

  var label         # name of the sensor
  var on_event      # function that gets every event, or nil

  def init(addr, name)
    self.label = name != nil ? name : self.NAME
    super(self).init(addr, self.label)
  end

  def every_50ms() self.every_250ms() end

  # Publishes {"<name>":<event>}.
  def event(event)
    self.send(self.PREFIX, self.LAST, {self.label: event})
    var on_event = self.on_event
    if on_event != nil on_event(event) end
  end

  # Publishes a map under Prefix<prefix>: 2 is stat, 3 is tele. FullTopic may hold every token but
  # %id%. Without a connection the message is lost, as in Tasmota.
  def send(prefix, last, message)
    import json
    import mqtt
    import string
    if !mqtt.connected() return end
    var topic = newmota.cmd("FullTopic", true)["FullTopic"]
    var tokens = {"%prefix%": "Prefix" + str(prefix), "%topic%": "Topic", "%hostname%": "Hostname"}
    for token : tokens.keys()
      if string.find(topic, token) >= 0
        var command = tokens[token]
        topic = string.replace(topic, token, newmota.cmd(command, true)[command])
      end
    end
    mqtt.publish(topic + (topic[-1] == "/" ? "" : "/") + last, json.dump(message))
  end
end
