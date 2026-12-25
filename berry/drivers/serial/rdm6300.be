# RDM6300 and RDM630 readers for 125 kHz EM4100 tags on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The reader's TX goes to rx. Supply 5 V; use a divider for TX if it is 5 V too. Not tested on
# hardware.
#
# Needs serial_driver.be and serial_reader.be first; USE_MQTT.
# app.be:       var rfid = Rdm6300(RX_PIN)
#               newmota.add_driver(rfid)
#               rfid.on_read = def (tag) print("tag", tag["UID"]) end          # optional
#
# Every tag is published as Tasmota does, tele/<topic>/SENSOR {"RDM6300":{"UID":"008EC793"}}. The
# reader repeats a tag while it is there; it counts again 2 s after the last event.
#
# The frame follows Handson Technology's RDM6300 user guide.

#@ solidify:Rdm6300
#@ requires:USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Rdm6300 : Serial_Reader
  static var NAME = "RDM6300"

  var pause         # ticks until the next tag counts

  def init(rx, name)
    self.pause = 0
    super(self).init(rx, nil, 9600, name)
  end

  def every_100ms()
    if self.pause > 0 self.pause -= 1 end
    self.poll()
  end

  def frame_size(buf, at)
    return buf[at] == 0x02 ? 14 : 0
  end

  # 02, ten hex digits of version and tag, two of their XOR, 03. The tag stays text: it does not fit
  # a Berry number without a sign.
  def frame(buf, at, count)
    if buf[at + 13] != 0x03 return false end
    var sum = 0
    for i : at + 1 .. at + 12
      var digit = buf[i]
      if digit >= 0x30 && digit <= 0x39 digit -= 0x30
      elif digit >= 0x41 && digit <= 0x46 digit -= 0x37
      else return false end
      sum ^= i - at & 1 ? digit << 4 : digit
    end
    if sum != 0 return false end
    var uid = buf[at + 3 .. at + 10].asstring()
    if self.pause == 0 && uid != "00000000"
      self.pause = 20
      self.event({"UID": uid})
    end
    return true
  end
end
