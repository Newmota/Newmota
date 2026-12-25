# AS608, ZFM-20, R503 and other fingerprint readers with the same protocol on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The reader's TX goes to rx, its RX to tx. Supply and signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_reader.be first; USE_MQTT.
# app.be:       var finger = As608(RX_PIN, TX_PIN)
#               newmota.add_driver(finger)
#               finger.on_read = def (event) print("finger", event) end        # optional
#
# Published on stat/<topic>/RESULT, as Tasmota does: {"FPrint":{"Id":3,"Confidence":120}} for a
# known finger and {"FPrint":"NOMATCH"} for another. A finger counts once until it is lifted.
#
# Tasmota's commands. The first two change the reader's memory:
#   FpEnroll 5             learns a finger as number 5: place it, lift it, place it again, as the
#                          messages {"FpEnroll":"Place finger"} say. FpEnroll 0 ends it.
#   FpDelete 5             deletes number 5, FpDelete 0 all; the result comes as a message
#   FpCount                how many fingers are stored
#
# finger.led(3, 0, 2, 0) sets the ring of an R503: 1 breathing, 2 flashing, 3 on, 4 off, 5 and 6
# fade in and out; speed; 1 red, 2 blue, 3 purple; how often, 0 for ever.
#
# Packets and commands follow Zhian's ZFM-20 manual V1.4 and Grow's R503 manual. The driver expects
# the factory address FFFFFFFF, no password and 57600 baud.

#@ solidify:As608
#@ requires:USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class As608 : Serial_Reader
  static var NAME = "FPrint"
  static var PREFIX = 2, LAST = "RESULT"       # unlike the tags of other readers
  # Commands
  static var IMAGE = 1, FEATURES = 2, SEARCH = 4, MODEL = 5, STORE = 6, DELETE = 12, EMPTY = 13
  static var SETTINGS = 15, COUNT = 29, LED = 53
  static var TIMEOUT = 20        # ticks to wait for an answer

  var waiting       # command that is not answered yet, or nil
  var missed        # ticks since it was sent
  var capacity      # fingers the reader can store, nil until it has answered
  var stored        # fingers it has stored
  var jobs          # commands to send before the next search
  var held          # true until the finger is lifted
  var enroll        # number to learn, 0 for none
  var second        # true when the finger is to be placed again

  def init(rx, tx, name)
    self.jobs = []
    self.enroll = 0
    self.held = false
    super(self).init(rx, tx, 57600, name)
    newmota.add_cmd("FpEnroll", / cmd, idx, payload -> self.command_enroll(payload))
    newmota.add_cmd("FpDelete", / cmd, idx, payload -> self.command_delete(payload))
    newmota.add_cmd("FpCount", / -> self.command_count())
  end

  # values: bytes after the command, or nil.
  def send(command, values)
    var data = bytes("EF01FFFFFFFF01")
    data.add(values != nil ? values.size() + 3 : 3, -2)
    data.add(command, 1)
    if values != nil data .. values end
    data.add(self.sum(data, 6, data.size() - 6), -2)
    self.port.write(data)
    self.waiting = command
    self.missed = 0
  end

  def every_100ms()
    self.poll()
    if self.waiting != nil
      self.missed += 1
      if self.missed <= self.TIMEOUT return end
      self.capacity = nil                  # silent: start over
    end
    if self.capacity == nil
      self.send(self.SETTINGS)
    elif self.jobs.size() > 0
      var job = self.jobs.pop(0)
      self.send(job[0], job[1])
    else
      self.send(self.IMAGE)
    end
  end

  def led(control, speed, colour, count)
    var values = bytes()
    values.add(control, 1)
    values.add(speed, 1)
    values.add(colour, 1)
    values.add(count, 1)
    self.jobs.push([self.LED, values])
  end

  def message(name, text)
    self.publish(self.PREFIX, self.LAST, {name: text})
  end

  def command_enroll(payload)
    var id = int(payload)
    if payload == "0"
      self.enroll = 0
      newmota.resp_cmnd_str("Reset")
    elif self.enroll > 0
      newmota.resp_cmnd_str("Active")
    elif id > 0
      self.enroll = id
      self.second = false
      newmota.resp_cmnd_str("Place finger")
    else
      newmota.resp_cmnd_str("Inactive")
    end
  end

  # Only a plain 0 empties the library.
  def command_delete(payload)
    var id = int(payload)
    if payload == "0"
      self.jobs.push([self.EMPTY, nil])
    elif id > 0
      var values = bytes()
      values.add(id, -2)
      values.add(1, -2)
      self.jobs.push([self.DELETE, values])
    else
      newmota.resp_cmnd_error()
      return
    end
    self.jobs.push([self.COUNT, nil])
    newmota.resp_cmnd_done()
  end

  def command_count()
    if self.stored == nil
      newmota.resp_cmnd_failed()           # the reader has not answered yet
    else
      newmota.resp_cmnd('{"FpCount":' + str(self.stored) + '}')
    end
  end

  # EF 01, address, 07, length, result, values, checksum
  def frame_size(buf, at)
    if buf[at] != 0xEF return 0 end
    if at + 9 > buf.size() return 9 end
    if buf[at + 1] != 1 || buf[at + 6] != 7 ||
       (buf.get(at + 2, 2) & buf.get(at + 4, 2)) != 0xFFFF return 0 end
    var length = buf.get(at + 7, -2)
    return length >= 3 && length <= 32 ? 9 + length : 0
  end

  def frame(buf, at, count)
    if (self.sum(buf, at + 6, count - 8) & 0xFFFF) != buf.get(at + count - 2, -2) return false end
    var command = self.waiting
    self.waiting = nil
    if command != nil self.answer(command, buf[at + 9], buf, at + 10, count - 12) end
    return true
  end

  # result 0 is success, 2 no finger. at: place of count values.
  def answer(command, result, buf, at, count)
    if command == self.IMAGE
      if result == 2
        if self.held && self.enroll > 0
          self.message("FpEnroll", self.second ? "Place same finger again" : "Place finger")
        end
        self.held = false
      elif result == 0 && !self.held
        self.held = true
        self.send(self.FEATURES, bytes(self.enroll > 0 && self.second ? "02" : "01"))
      end
    elif command == self.FEATURES
      if result != 0
        self.held = false                  # a poor image: try again
      elif self.enroll == 0
        var values = bytes("010000")
        values.add(self.capacity, -2)
        self.send(self.SEARCH, values)
      elif self.second
        self.send(self.MODEL)
      else
        self.second = true
        self.message("FpEnroll", "Remove finger")
      end
    elif command == self.SEARCH
      if result == 0
        self.event({"Id": buf.get(at, -2), "Confidence": buf.get(at + 2, -2)})
      elif result == 9
        self.event("NOMATCH")
      end
    elif command == self.MODEL
      if result == 0
        var values = bytes("01")
        values.add(self.enroll, -2)
        self.send(self.STORE, values)
      else
        self.second = false
        self.message("FpEnroll", "Fingerprint did not match")
      end
    elif command == self.STORE
      self.message("FpEnroll", result == 0 ? "Done" : "Error")
      self.enroll = 0
      self.jobs.push([self.COUNT, nil])
    elif command == self.DELETE || command == self.EMPTY
      self.message("FpDelete", result == 0 ? "Done" : "Error")
    elif command == self.SETTINGS && result == 0 && count == 16
      self.capacity = buf.get(at + 4, -2)
      self.jobs.push([self.COUNT, nil])
    elif command == self.COUNT && result == 0
      self.stored = buf.get(at, -2)
    end
  end

  # Berry calls deinit() again when it frees the instance. A newer one may own the commands by then.
  def deinit()
    if self.port == nil return end
    for command : ["FpEnroll", "FpDelete", "FpCount"]
      newmota.remove_cmd(command)
    end
    super(self).deinit()
    self.port = nil
  end
end
