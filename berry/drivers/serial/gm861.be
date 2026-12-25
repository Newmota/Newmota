# GM861 barcode and QR code reader on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The reader's TXD goes to rx, its RXD to tx. Signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_reader.be first; USE_MQTT.
# app.be:       var scanner = Gm861(RX_PIN, TX_PIN)
#               newmota.add_driver(scanner)
#               scanner.on_read = def (code) print("code", code["Code"]) end   # optional
#
# Every code is published as Tasmota does, tele/<topic>/SENSOR {"GM861":{"Code":"4006381333931"}},
# with "AIM":"E0" before it when the reader sends the AIM ID (GM861Zone208 128).
#
# Tasmota's commands:
#   GM861Zone<n>           publishes zone byte n; GM861Zone<n> <value> sets it until power is off
#   GM861Save              writes all zone bytes to the reader's flash
#   GM861Reset 1           back to the factory settings
#   GM861Dump              logs zone bytes 0 to 97
#
# At the start the driver sets three zone bytes, which power-off forgets: 0 for light, sound and
# continuous reading, 3 for output, 13 for output on the UART. Tasmota sets 13 to A0, where text
# beyond ASCII comes as GBK; AC selects UTF-8, which JSON needs. A code must end with CR or CR LF,
# the default.
#
# Commands and zone bytes follow the "GM861 Series Bar Code Reader Module User Manual".

#@ solidify:Gm861
#@ requires:USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Gm861 : Serial_Reader
  static var NAME = "GM861"

  var queue         # commands to send, one per tick; nil is a pause
  var zone          # zone byte that was asked for, or nil

  def init(rx, tx, name)
    self.queue = [nil, nil, nil]           # the reader starts, too
    super(self).init(rx, tx, 9600, name)
    self.setup()
    newmota.add_cmd("GM861Zone", / cmd, idx, payload -> self.command_zone(idx, payload))
    newmota.add_cmd("GM861Save", / -> self.command(9, 0, 0))
    newmota.add_cmd("GM861Reset", / cmd, idx, payload -> self.command_reset(payload))
    newmota.add_cmd("GM861Dump", / -> self.command(7, 0, 98))
  end

  def setup()
    self.queue.push([8, 0, 0xD6])
    self.queue.push([8, 3, 0x01])
    self.queue.push([8, 13, 0xAC])
  end

  def crc(buf, at, count)
    var crc = 0
    for i : at .. at + count - 1
      crc ^= buf[i] << 8
      for bit : 0 .. 7
        crc = crc & 0x8000 ? ((crc << 1) ^ 0x1021) & 0xFFFF : crc << 1
      end
    end
    return crc
  end

  # code: 7 reads, 8 writes, 9 saves. The baud rate, zone 42, has two bytes, low one first.
  def send(code, zone, value)
    var width = code == 8 && zone == 42 ? 2 : 1
    var data = bytes("7E00")
    data.add(code, 1)
    data.add(width, 1)
    data.add(zone, -2)
    data.add(value, width)
    data.add(self.crc(data, 2, data.size() - 2), -2)
    self.port.write(data)
  end

  def command(code, zone, value)
    self.queue.push([code, zone, value])
    newmota.resp_cmnd_done()
  end

  def command_zone(zone, payload)
    if payload != ""
      self.queue.push([8, zone, int(payload)])
      newmota.resp_cmnd('{"GM861Zone' + str(zone) + '":' + str(int(payload)) + '}')
    else
      self.zone = zone
      self.command(7, zone, zone == 42 ? 2 : 1)
    end
  end

  def command_reset(payload)
    if payload != "1"
      newmota.resp_cmnd_error()
      return
    end
    self.command(8, 0xD9, 0x50)
    for i : 1 .. 7 self.queue.push(nil) end
    self.setup()
  end

  def every_250ms()
    self.poll()
    if self.queue.size() > 0
      var next = self.queue.pop(0)
      if next != nil self.send(next[0], next[1], next[2]) end
    end
  end

  # An answer is 02 00 00, length, data, CRC; a code is a line of text.
  def frame_size(buf, at)
    if buf[at] != 2 return self.line_size(buf, at) end
    if at + 4 > buf.size() return 4 end
    return buf[at + 1] == 0 && buf[at + 2] == 0 ? 6 + buf[at + 3] : 0
  end

  def frame(buf, at, count)
    if buf[at] != 2
      if buf[at + count - 1] < 0x20 self.code(buf, at, count) end
      return true
    end
    if self.crc(buf, at + 2, count - 4) != buf.get(at + count - 2, -2) return false end
    if count > 8
      log("GM8: " + buf[at + 4 .. at + count - 3].tohex(), 2)
    elif self.zone != nil
      self.publish(2, "RESULT", {"GM861Zone" + str(self.zone): buf.get(at + 4, count - 6)})
      self.zone = nil
    end
    return true
  end

  def code(buf, at, count)
    var text = bytes()
    for i : at .. at + count - 1
      if buf[i] >= 0x20 && buf[i] != 0x7F text.add(buf[i], 1) end
    end
    if text.size() == 0 return end
    var event = {}
    if text[0] == 0x5D && text.size() > 3        # "]", two characters of AIM ID, code
      event["AIM"] = text[1 .. 2].asstring()
      text = text[3 ..]
    end
    event["Code"] = text.asstring()
    self.event(event)
  end

  # Berry calls deinit() again when it frees the instance. A newer one may own the commands by then.
  def deinit()
    if self.port == nil return end
    for command : ["Zone", "Save", "Reset", "Dump"]
      newmota.remove_cmd("GM861" + command)
    end
    super(self).deinit()
    self.port = nil
  end
end
