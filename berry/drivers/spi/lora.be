# Lora: base class for LoRa radios that send and receive plain packets, on Serial_Reader. Commands and
# output as Tasmota's xdrv_73_9_lora.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs serial_driver.be and serial_reader.be from the serial folder first; USE_MQTT. The radios are
# sx127x.be and sx126x.be. LoRaWAN is not supported. Not tested on hardware.
#
#   LoRaSend Hello         sends "Hello" and a line feed; LoRaSend2 without it, LoRaSend3 with the
#                          escapes \n, \x41 and so on, LoRaSend4 as LoRaSend2, LoRaSend5 the hex bytes
#                          48656C6C6F, LoRaSend6 the decimal ones 72,101. 11 to 16 do the same with
#                          inverted IQ. 1 to 3 also show received packets as text, 4 to 6 as hex.
#   LoRaConfig             shows the settings; {"Frequency":868.1,"SpreadingFactor":7} changes some,
#                          1, 31 and 41 set the defaults for EU868, EU433 and AU915
#   LoRaCommand <topic> <command>    runs a command on the device with this topic, which needs
#   LoRaOption4 1          there. Anyone in range can send such packets: they carry no password.
#   LoRaOption6 1          receives with inverted IQ
#   LoRaInit               sets the radio up again
#
#   radio.send(bytes("48656C6C6F"))    false when it cannot be sent; a second argument true inverts IQ
#   radio.config({"Frequency": 868.1})
#   radio.airtime(20)                  milliseconds for a packet of 20 bytes
#   radio.on_read = def (packet) print(packet["Data"], packet["RSSI"], packet["SNR"]) end
#
# A packet is published as tele/<topic>/RESULT {"LoRaReceived":"Hello","RSSI":-57.0,"SNR":9.5}, with
# SetOption4 1 as tele/<topic>/LORARECEIVED; one with a wrong checksum is dropped. The settings are
# stored with the persist module when a command or config() changes them. Commands and stored settings
# belong to the first radio; a second one starts with the defaults and is used by its methods.
#
# Nothing waits while a packet is on the air: up to 8 more wait for their turn. The radio is asked
# every 50 ms for a received packet; when two arrive in between, the first one is lost. Only setting up
# the radio waits, about 7 ms for an SX127x and 20 ms for an SX126x (calculated): at the start, after a
# change of the settings, and each second while the radio is missing.
#
# The driver does not limit the time on the air, nor does Tasmota: who sends has to keep the rules
# for the frequency, power and duty cycle of the country.

#@ solidify:Lora
#@ requires:USE_BERRY_SPI,USE_BERRY_GPIO,USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Lora : Serial_Reader
  static var NAME = "LoRa", LAST = "RESULT"
  static var COMMANDS = ["LoRaSend", "LoRaConfig", "LoRaCommand", "LoRaOption", "LoRaInit"]
  static var REGIONS = ["EU868", "US915", "CN779", "EU433", "AU915", "CN470", "AS923", "KR920",
    "IN865", "RU864"]
  static var FIELDS = ["Region", "Frequency", "Bandwidth", "SpreadingFactor", "CodingRate4", "SyncWord",
    "OutputPower", "PreambleLength", "CurrentLimit", "ImplicitHeader", "CrcBytes"]
  static var BANDWIDTHS = [7.8, 10.4, 15.6, 20.8, 31.25, 41.7, 62.5, 125.0, 250.0, 500.0]      # kHz
  # Lowest and highest value; the radio's LIMITS has the others.
  static var RANGES = {"Region": [0, 9], "CodingRate4": [5, 8], "SyncWord": [0, 255],
    "PreambleLength": [1, 65535], "ImplicitHeader": [0, 255], "CrcBytes": [0, 4]}
  static var LIMITS = {}
  static var ESCAPES = {"\\": 0x5C, "a": 0x07, "b": 0x08, "e": 0x1B, "f": 0x0C, "n": 0x0A, "r": 0x0D,
    "s": 0x20, "t": 0x09, "v": 0x0B, "\"": 0x22}

  var settings
  var options       # bit 3 is LoRaOption4, bit 5 LoRaOption6
  var raw           # shows packets as hex
  var ready         # the radio is there and set up
  var sending       # time when a packet must be out, or nil
  var queue         # packets that wait
  var changed       # new settings wait for the end of a packet
  var reset_pin
  var rssi, snr     # of the last packet

  # A radio class has opened the port. It supplies
  #   def setup() ... end                 # resets and sets up the radio; true when it is there
  #   def listen() ... end                # starts to receive
  #   def transmit(data, invert) ... end  # starts to send
  #   def check() ... end                 # true for a sent packet, the bytes of a received one, or nil
  #   def alive() ... end                 # false when the radio lost its settings
  def init(reset_pin)
    import global
    import persist
    self.name = self.NAME
    self.reset_pin = reset_pin
    self.options = 0
    self.raw = false
    self.changed = false
    self.queue = []
    self.settings = self.defaults(0)
    var first = global.lora_radio == nil
    var stored = first ? persist.find("lora") : nil
    if stored != nil
      self.options = stored.find("Options", 0)
      self.apply(stored)
    end
    self.restart()
    if !self.ready log(f"LoRa: {self.NAME} not found", 2) end
    if !first return end
    global.lora_radio = self
    for name : self.COMMANDS
      newmota.add_cmd(name, def (cmd, idx, payload, json)
        global.lora_radio.command(name, idx, payload, json)
      end)
    end
  end

  static def defaults(region)
    return {"Region": region, "Frequency": region == 3 ? 433.175 : region == 4 ? 915.2 : 868.0,
      "Bandwidth": 125.0, "SpreadingFactor": 9, "CodingRate4": 7, "SyncWord": 0x12, "OutputPower": 10,
      "PreambleLength": 8, "CurrentLimit": 60.0, "ImplicitHeader": 0, "CrcBytes": 2}
  end

  # Takes over the fields of a map that the radio can do, in upper or lower case.
  def apply(values)
    import string
    for key : values.keys()
      var value = values[key]
      if type(value) != "int" && type(value) != "real" continue end
      for field : self.FIELDS
        if string.tolower(field) != string.tolower(key) continue end
        if field == "Bandwidth"
          for width : self.BANDWIDTHS
            if value > width - 0.06 && value < width + 0.06 self.settings[field] = width end
          end
        else
          var span = self.LIMITS.find(field, self.RANGES.find(field))
          if value < span[0] || value > span[1] continue end
          self.settings[field] = field == "Frequency" || field == "CurrentLimit" ? real(value) : int(value)
        end
      end
    end
  end

  def config(values)
    self.apply(values)
    if self.sending != nil self.changed = true else self.restart() end
    self.store()
  end

  def store()
    import global
    import persist
    if global.lora_radio != self return end
    var stored = {"Options": self.options}
    for field : self.FIELDS stored[field] = self.settings[field] end
    persist.lora = stored
    persist.save()
  end

  def restart()
    self.sending = nil
    self.changed = false
    self.ready = false
    try
      if self.reset_pin != nil
        import gpio
        gpio.pin_mode(self.reset_pin, gpio.OUTPUT)
        gpio.digital_write(self.reset_pin, 0)
        newmota.delay(1)
        gpio.digital_write(self.reset_pin, 1)
        newmota.delay(6)
      end
      self.ready = self.setup()
      if self.ready self.next() end
    except "io_error"
    end
    if !self.ready self.queue.clear() end
  end

  # Sends the next packet, or receives.
  def next()
    if self.queue.size() == 0 return self.listen() end
    var packet = self.queue.pop(0)
    self.transmit(packet[0], packet[1])
    self.sending = newmota.millis(self.airtime(packet[0].size()) + 1000)
  end

  def send(data, invert)
    if !self.ready || data.size() == 0 || data.size() > 255 || self.queue.size() >= 8 return false end
    self.queue.push([data, invert == true])
    if self.sending == nil
      try
        self.next()
      except "io_error"
        self.ready = false
      end
    end
    return self.ready
  end

  # Milliseconds, from the formula in Semtech's data sheets.
  def airtime(count)
    var spread = self.settings["SpreadingFactor"]
    var symbol = (1 << spread) / self.settings["Bandwidth"]
    var bits = 8 * count - 4 * spread + 28 + (self.settings["CrcBytes"] != 0 ? 16 : 0) -
      (self.settings["ImplicitHeader"] != 0 ? 20 : 0)
    var unit = 4 * (spread - 2 * self.slow())
    var symbols = bits > 0 ? (bits + unit - 1) / unit * self.settings["CodingRate4"] : 0
    return int((self.settings["PreambleLength"] + 12.25 + symbols) * symbol) + 1
  end

  # 1 for the low data rate optimization, which symbols from 16 ms on need.
  def slow()
    return (1 << self.settings["SpreadingFactor"]) / self.settings["Bandwidth"] >= 16 ? 1 : 0
  end

  def every_50ms()
    if !self.ready return end
    var packet
    try
      packet = self.check()
      if packet == true
        self.sending = nil
        if self.changed self.restart() else self.next() end
        return
      end
    except "io_error"
      self.ready = false
      packet = nil
    end
    if self.sending != nil && newmota.time_reached(self.sending)
      log("LoRa: packet not sent", 2)
      self.restart()
    end
    if packet != nil self.receive(packet) end
  end

  def every_second()
    try
      if self.ready && (self.sending != nil || self.alive()) return end
    except "io_error"
    end
    self.restart()
  end

  def receive(data)
    import json
    import string
    var on_read = self.on_read
    if on_read != nil on_read({"Data": data, "RSSI": self.rssi, "SNR": self.snr}) end
    var raw = self.raw
    if data[0] == 0x17                      # LoRaCommand: topic, blank and command
      data = data[1 .. data.size() - 1]
      var text = data.asstring()
      var blank = string.find(text, " ")
      if self.options & 8 != 0 && blank > 0 &&
         string.tolower(text[0 .. blank - 1]) == string.tolower(newmota.cmd("Topic", true)["Topic"])
        newmota.cmd(text[blank + 1 .. -1])
        return
      end
    end
    for i : 0 .. data.size() - 1
      if data[i] == 0 raw = true end
    end
    var text = raw ? data.tohex() : data.asstring()
    if raw || text == "" || text[0] != "{" text = json.dump(text) end
    var named = newmota.cmd("SetOption4", true)["SetOption4"] == "ON"
    self.publish(self.PREFIX, named ? "LORARECEIVED" : self.LAST,
      '{"LoRaReceived":' + text + f',"RSSI":{self.rssi:.1f},"SNR":{self.snr:.1f}' + "}")
  end

  # Bytes of a LoRaSend payload. Tasmota cuts at the same lengths; a wrong hex digit counts as 0.
  def parse(kind, payload)
    import string
    if kind == 6
      var data = bytes()
      for word : string.split(payload, ",") data.add(int(word) & 0xFF, 1) end
      return data
    end
    if kind == 5
      return bytes(string.tr(payload, " ", ""))
    end
    if size(payload) > 250 payload = payload[0 .. 249] end
    var data = bytes()
    if kind != 3
      data.fromstring(payload)
      return kind == 1 ? data.add(0x0A, 1) : data
    end
    var i = 0
    while i < size(payload)
      var char = payload[i]
      i += 1
      if char == "\\" && i < size(payload)
        char = payload[i]
        i += 1
        if char == "x"
          var value = 0
          while i < size(payload)
            var digit = string.find("0123456789abcdef", string.tolower(payload[i]))
            if digit < 0 break end
            value = value << 4 & 0xF0 | digit
            i += 1
          end
          data.add(value, 1)
          continue
        elif self.ESCAPES.contains(char)
          data.add(self.ESCAPES[char], 1)
          continue
        end
        data.add(0x5C, 1)                   # an unknown escape stays as it is
      end
      data .. bytes().fromstring(char)
    end
    return data
  end

  def command(name, idx, payload, json)
    if name == "LoRaSend"
      var kind = idx > 9 ? idx - 10 : idx
      if kind < 1 || kind > 6 return newmota.resp_cmnd_error() end
      self.raw = kind > 3
      if payload == "" return newmota.resp_cmnd_done() end
      var data = self.parse(kind, payload)
      if data.size() > 251 data.resize(251) end
      return self.send(data, idx > 9) ? newmota.resp_cmnd_done() : newmota.resp_cmnd_failed()
    elif name == "LoRaCommand"
      if payload == "" return newmota.resp_cmnd_error() end
      var data = bytes("17") .. bytes().fromstring(payload)
      if data.size() > 250 data.resize(250) end
      return self.send(data) ? newmota.resp_cmnd_done() : newmota.resp_cmnd_failed()
    elif name == "LoRaOption"
      import string
      if idx != 4 && idx != 6 return newmota.resp_cmnd_error() end      # the others: LoRaWAN
      var bit = 1 << (idx - 1)
      var on = {"0": false, "OFF": false, "1": true, "ON": true}.find(string.toupper(payload))
      if on != nil && on != (self.options & bit != 0)
        self.options = self.options ^ bit
        if idx == 6 self.config({}) else self.store() end
      end
      return newmota.resp_cmnd(f'{{"LoRaOption{idx}":"' + (self.options & bit != 0 ? 'ON"}' : 'OFF"}'))
    elif name == "LoRaInit"
      self.restart()
      return self.ready ? newmota.resp_cmnd_done() : newmota.resp_cmnd_failed()
    end
    if isinstance(json, map)
      self.config(json)
    elif payload != ""
      var preset = int(payload)
      if preset <= 0 || preset % 2 == 0 return newmota.resp_cmnd_error() end        # 2: LoRaWAN
      var region = preset / 10 % 16
      self.config(self.defaults(region > 9 ? 0 : region))
    end
    var answer = f'"Region":"{self.REGIONS[self.settings["Region"]]}"'
    for i : 1 .. size(self.FIELDS) - 1
      answer += f',"{self.FIELDS[i]}":{self.settings[self.FIELDS[i]]}'
    end
    newmota.resp_cmnd('{"LoRaConfig":{' + answer + "}}")
  end

  # Berry calls deinit() again when it frees the instance.
  def deinit()
    import global
    if self.port == nil return end
    self.port.close()
    self.port = nil
    self.ready = false
    if global.lora_radio != self return end
    global.lora_radio = nil
    for name : self.COMMANDS newmota.remove_cmd(name) end
  end
end
