# FM24Cxx and compatible FRAM on I2C, written from the data sheets of Ramtron and Cypress
# (FM24CL04B, FM24CL16, FM24CL64B, FM24W256, FM24V10) and Fujitsu (MB85RC256V, MB85RC1MT); commands
# as Tasmota's xdrv_93_fm24cxx.ino.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_command.be first. Not tested on hardware.
# app.be:       var fram = Fm24cxx(0x50, 32768, 1024)
# Fm24cxx(addr, capacity, block); 0x57, 8192 bytes and one block without them, as in Tasmota. The
# capacity is in bytes, not in the kilobits of the chip's name, up to 131072.
#
#   fram.write(100, bytes("0102FF"))   true when the chip has it
#   fram.read(100, 3)                  bytes, or nil
#   fram.fill(0, 1024)                 zeros
# A range beyond the end is refused. Every write is read back, so a chip with its WP pin at high
# level gives false. What was written before a failure stays.
#   FramInfo    FramRead 0    FramReadFormat 0    FramReadString 0    FramErase 0    FramErase all
#   FramWrite 0 01 02 FF    FramWriteString 0 text
# are Tasmota's for block 0; the last two fill the rest of the block with zeros. FramRead2 and so on
# are for the second chip. Without a block number, Tasmota takes block 0 for any word; here it
# fails.
#
# LIMITS: Berry stops a script after 4 s. Write or fill no more than 8192 bytes at once; the
# commands refuse larger blocks as "too big", so chips from 16384 bytes on need a block size, 1024
# for example. FramRead shows up to 480 bytes, FramReadString about 900.
#
# ADDRESS: chips up to 2048 bytes have a part of the byte address in the I2C address: 2048 bytes
# take all of 0x50 to 0x57, 131072 bytes take two addresses. RTCs, EEPROMs, ENS160, QMP6988 and
# AP33772S are there as well.
# The driver writes nothing by itself, not even to look for the chip: anything that answers is
# taken. Do not create it for an address where another device may be: for one with 8-bit registers,
# even the address of a read command is a write.
#
# 24Cxx EEPROMs are not supported: they need pages and time to write.
# Not confirmed: about 3 s to erase 8192 bytes, calculated from the speed of the bus.

#@ solidify:Fm24cxx
#@ requires:USE_I2C

class Fm24cxx : I2C_Command
  static var NAME = "FM24CXX", COMMANDS = ["FramInfo", "FramRead", "FramReadFormat",
    "FramReadString", "FramErase", "FramWrite", "FramWriteString"]
  static var MOST = 8192

  var capacity
  var block         # bytes of a block for the commands
  var page          # bytes behind one I2C address

  def init(addr, capacity, block)
    if capacity == nil capacity = 8192 end
    self.capacity = capacity
    self.block = block != nil && block > 0 && block < capacity ? block : capacity
    self.page = capacity <= 2048 ? 256 : 65536
    super(self).init((addr != nil ? addr : 0x57) & ~((capacity - 1) / self.page))
  end

  def start()
    return self.capacity > 0 && self.capacity <= 131072
  end

  def inside(position, count)
    return position >= 0 && count >= 0 && count <= self.capacity - position
  end

  # Starts a transfer at a position and returns its I2C address.
  def begin(position)
    var addr = self.addr | position / self.page
    self.wire._begin_transmission(addr)
    if self.page > 256 self.wire._write(position >> 8 & 0xFF) end
    self.wire._write(position & 0xFF)
    return addr
  end

  # Bytes for one transfer.
  def part(position, count)
    var rest = self.page - position % self.page
    if rest < count count = rest end
    return count < 32 ? count : 32
  end

  def read(position, count)
    if !self.inside(position, count) return nil end
    var data = bytes()
    while count > 0
      var length = self.part(position, count)
      var addr = self.begin(position)
      if self.wire._end_transmission(false) != 0 || self.wire._request_from(addr, length) != length
        return nil
      end
      for i : 1 .. length data.add(self.wire._read(), 1) end
      position += length
      count -= length
    end
    return data
  end

  def write(position, data)
    var count = size(data)
    if !self.inside(position, count) return false end
    var done = 0
    while done < count
      var length = self.part(position + done, count - done)
      var piece = data[done .. done + length - 1]
      self.begin(position + done)
      self.wire._write(piece)
      if self.wire._end_transmission() != 0 ||
        self.read(position + done, length) != piece return false end
      done += length
    end
    return true
  end

  def fill(position, count)
    if !self.inside(position, count) return false end
    while count > 0
      var length = self.part(position, count)
      if !self.write(position, bytes(-length)) return false end
      position += length
      count -= length
    end
    return true
  end

  # First word and the rest of a payload, separated by spaces, tabs or commas.
  static def split(payload)
    import string
    var parts = ["", ""]
    var at = 0
    for i : 0 .. 1
      while at < size(payload) && string.find(" \t,", payload[at]) >= 0 at += 1 end
      if i == 1 && at < size(payload) parts[1] = payload[at .. ] end
      while i == 0 && at < size(payload) && string.find(" \t,", payload[at]) < 0
        parts[0] += payload[at]
        at += 1
      end
    end
    return parts
  end

  # Tasmota's reading of hexadecimal bytes: 0x and everything that is no digit is skipped.
  static def parse(text)
    import string
    text = string.replace(string.toupper(text), "0X", "")
    var digits = []
    for i : 0 .. size(text) - 1
      if string.find("0123456789ABCDEF", text[i]) >= 0 digits.push(text[i]) end
    end
    if size(digits) % 2 digits.pop() end
    return bytes(digits.concat())
  end

  # Members of the answer: a text or false for a failure.
  def command(name, payload)
    var words = self.split(payload)
    var value = self.execute(name, words[0], words[1])
    if value == false return newmota.resp_cmnd_failed() end
    var suffix = self.number > 0 ? str(self.number + 1) : ""
    newmota.resp_cmnd(f'{{"{name}{suffix}":' + value + "}")
  end

  def execute(name, word, text)
    import string
    var blocks = (self.capacity + self.block - 1) / self.block
    if name == "FramInfo"
      if !self.wire.detect(self.addr) return '"not detected"' end
      return f'{{"bus":{self.wire.bus},"addr":"0x{self.addr:02X}","size":{self.capacity},' +
        f'"block":{self.block},"blocks":{blocks}}}'
    end
    var reading = name == "FramRead" || name == "FramReadString"
    if word == "" return reading ? f'"usage: {name} <block>"' : false end
    if name == "FramErase" && string.toupper(word) == "ALL"
      if self.capacity > self.MOST
        return f'{{"error":"too big","bytes":{self.capacity},"max":{self.MOST}}}'
      end
      return self.fill(0, self.capacity) ? '"all"' : false
    end
    var index = int(word)
    if str(index) != word || index < 0 || index >= blocks return false end
    var from = index * self.block
    var length = self.capacity - from < self.block ? self.capacity - from : self.block
    if name == "FramReadString" return self.read_string(index, from, length) end
    var most = name == "FramRead" ? 480 : self.MOST
    if length > most
      return f'{{"error":"too big","block":{index},"bytes":{length},"max":{most}}}'
    end
    if name == "FramErase" return self.fill(from, length) ? word : false end
    if name == "FramRead"
      var data = self.read(from, length)
      return data != nil ? f'{{"block":{index},"bytes":{length},"data":"{data.tohex()}"}}' : false
    end
    if name == "FramReadFormat"
      for at : 0 .. (length - 1) / 16
        var data = self.read(from + at * 16, length - at * 16 < 16 ? length - at * 16 : 16)
        if data == nil return false end
        log(f"FM24CXX: 0x{from + at * 16:04X}: {data.tohex()}", 2)
      end
      return f'{{"block":{index},"bytes":{length}}}'
    end
    return self.write_block(name, index, from, length, text)
  end

  # Text up to the first 0, shorter when its JSON form would not fit into the answer.
  def read_string(index, from, length)
    import json
    var data = bytes()
    var ended = false
    while !ended && size(data) < length && size(data) < 900
      var rest = length - size(data)
      var piece = self.read(from + size(data), rest < 30 ? rest : 30)
      if piece == nil return false end
      for i : 0 .. size(piece) - 1
        if piece[i] == 0
          ended = true
          break
        end
        data.add(piece[i], 1)
      end
    end
    var truncated = !ended && size(data) < length
    var text = json.dump(data.asstring())
    while size(text) > 930
      truncated = true
      data.resize(size(data) - 30)
      text = json.dump(data.asstring())
    end
    return f'{{"block":{index},"bytes":{size(data)},"truncated":{int(truncated)},"data":{text}}}'
  end

  # FramWrite and FramWriteString: the data and zeros up to the end of the block.
  def write_block(name, index, from, length, text)
    var hex = name == "FramWrite"
    if text == "" return hex ? '"write needs hex payload"' : '"write needs string payload"' end
    var data
    if hex
      data = self.parse(text)
      if size(data) == 0 return '"no hex bytes parsed"' end
    else
      if text[0] == '"'
        text = text[1 .. ]
        for i : 1 .. size(text)
          if text[-i] == '"'
            text = i < size(text) ? text[0 .. -i - 1] : ""
            break
          end
        end
      end
      data = bytes().fromstring(text)
    end
    var truncated = size(data) > length
    if truncated data.resize(length) end
    var count = size(data)
    if !self.write(from, data) || !self.fill(from + count, length - count) return false end
    return f'{{"block":{index},"bytes":{count},"filled":{length - count}' +
      (hex ? "}" : f',"truncated":{int(truncated)}}}')
  end
end
