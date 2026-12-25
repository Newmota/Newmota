# Serial_Reader: base class for UART devices that report events, on Serial_Driver.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs serial_driver.be first.
#
# A tag, a barcode or a finger is an event, not a value of the sensor module. event() publishes it
# as Tasmota does and hands it to on_read, which a script may set. A reader on SPI extends this class
# too: its init() opens an spi device as `port` and sets `name`.
#
# reader.on_read = def (event) print(event["UID"]) end

#@ solidify:Serial_Reader
#@ requires:USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Serial_Reader : Serial_Driver
  static var PREFIX = 3, LAST = "SENSOR"       # tele/<topic>/SENSOR; see publish()

  var name
  var on_read       # function that gets every event, or nil

  def init(rx, tx, baud, name)
    super(self).init(rx, tx, baud)
    self.name = name != nil ? name : self.NAME
  end

  # Publishes {"<name>":<event>}.
  def event(event)
    self.publish(self.PREFIX, self.LAST, {self.name: event})
    var on_read = self.on_read
    if on_read != nil on_read(event) end
  end

  # Publishes a map or a text under Prefix<prefix>: 2 is stat, 3 is tele. FullTopic may hold every
  # token but %id%. Without a connection the message is lost, as in Tasmota.
  def publish(prefix, last, message)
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
    mqtt.publish(topic + (topic[-1] == "/" ? "" : "/") + last,
      type(message) == "string" ? message : json.dump(message))
  end
end
