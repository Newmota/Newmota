# CC1101 sub-GHz radio that sends and receives packets through its FIFOs, on hardware SPI.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# SI goes to SPI MOSI, SO to SPI MISO, SCLK to SPI CLK, CSn to an Output Hi pin or a free one with a
# pull-up. GDO0 and GDO2 stay open. 26 MHz crystal, 3.3 V. Never send without an antenna.
# Not on BK7231N, BK7238 and BK7252, which have no SPI here. Not tested on hardware.
#
# Needs cc1101.be first. The profile is the 47 registers 00 to 2E in their order, for a 26 MHz crystal,
# as TI's SmartRF Studio computes them. Export all of them, also those with their value after a reset.
# PA is the output power, a PATABLE value for the frequency band.
# app.be:       var radio = Cc1101_Packet(CS_PIN, bytes("..."), PA)     # a fourth value: SPI bus 2
#               radio.on_read = def (packet) print(packet) end          # Data, RSSI in dBm, LQI
#               newmota.add_driver(radio)
#               radio.send(bytes("48656C6C6F"))
#
# Data is what follows the length byte: 1 to 61 bytes, or exactly PKTLEN, up to 62, with a fixed length.
# With an address filter its first byte is the address. A low LQI is a good one. A wrong checksum drops
# the packet. send() returns false for another length, without a radio and when 8 packets wait.
# tune(MHz) sets the frequency for all packets not yet on the air and needs a profile of the same band.
# rssi() is nil without a radio. sleep() drops what is being sent or waits; start() wakes the radio.
#
# Nothing waits while a packet is on the air. After a sent packet the radio receives by itself, so an
# answer may come at once. After a received one it is idle until the next look at it, every 50 ms: a packet
# that arrives in between is lost. send() and tune() let a packet come in from its sync word on and cut off
# its preamble. Setting up the radio waits about 5 ms: at the start and each second while it is missing.
# A lost radio drops the packets that wait.
#
# The driver changes in the profile: receive after a sent packet, idle after a received one, calibration
# before each start from idle, status bytes, no receive timeout, PKTLEN up to 61 with a variable length, one
# power level. It leaves out 29 to 2B, which TI's data sheet forbids to write. It does not limit the time
# on the air: who sends has to keep the rules for the frequency, power and duty cycle of the country.
#
# Written from TI's data sheet SWRS061I and errata SWRZ020E. That PATABLE value 00 is no carrier, for
# on-off keying, is not in them.

#@ solidify:Cc1101_Packet
#@ requires:USE_BERRY_SPI,USE_BERRY_DRIVERS

class Cc1101_Packet : Cc1101
  static var STX = 0x35
  static var SFRX = 0x3A
  static var SFTX = 0x3B
  static var MARCSTATE = 0xF5
  static var PKTSTATUS = 0xF8
  static var FSCAL1 = 0xA5
  static var TXBYTES = 0xFA
  static var RXBYTES = 0xFB
  static var PREAMBLE = bytes("02030406080C1018")

  var on_read
  var profile       # the registers 00 to 2E
  var pa
  var fixed         # length of all packets, or nil
  var frame         # for reading a register
  var ready         # the radio is there and set up; nil: not known yet
  var asleep
  var sending       # time when a packet must be out, or nil
  var queue         # packets that wait
  var changed       # a new frequency waits
  var unlocked      # the synthesizer found no lock

  def init(cs, profile, pa, bus)
    var p = profile.copy()
    if p.size() != 47 || p[0x08] & 0x32 != 0 || p[0x12] & 3 == 0 || p[0x06] == 0 ||
       (p[0x08] & 1 != 0 ? p[0x13] & 0x80 != 0 : p[0x06] > 62)
      raise "value_error", "CC1101 profile: 47 registers, FIFO mode, sync word, length up to 62, FEC only if fixed"
    end
    if p[0x08] & 1 == 0 self.fixed = p[0x06] elif p[0x06] > 61 p[0x06] = 61 end
    p[0x07] |= 0x04                                   # PKTCTRL1: append RSSI, LQI and checksum result
    p[0x16] = 0x07                                    # MCSM2: receive without a timeout
    p[0x17] = p[0x17] & 0x30 | 0x03                   # MCSM1: receive after sending, idle after receiving
    p[0x18] = p[0x18] & 0x0D | 0x10                   # MCSM0: calibrate from idle, no pin control
    p[0x22] = p[0x22] & 0x30 | (p[0x12] & 0x70 == 0x30 ? 1 : 0)     # FREND0: 1 for on-off keying
    self.profile = p
    self.pa = pa
    self.frame = bytes(-2)
    self.queue = []
    var word = (p[0x0D] << 16 | p[0x0E] << 8 | p[0x0F]) +
      p[0x0A] * ((256 + p[0x14]) << (p[0x13] & 3)) / 4
    super(self).init(cs, word * 26.0 / 65536, bus)
  end

  # While the radio changes a status register, it can be read wrongly: two equal values count.
  def read_reg(register)
    var frame = self.frame
    var value
    var tries = 6
    while tries > 0
      frame[0] = register
      self.port.transfer(frame, frame)
      if frame[1] == value break end
      value = frame[1]
      tries -= 1
    end
    return value
  end

  # Resets the radio, also from sleep, and sends what waits or receives.
  def start()
    var found = false
    self.asleep = false
    self.sending = nil
    try
      self.strobe(self.SIDLE)    # the chip select wakes the crystal
      newmota.delay(2)
      self.strobe(self.SRES)
      newmota.delay(2)
      if self.setup()
        self.next()
        found = true
      end
    except "io_error"
    end
    if !found
      if self.ready != false log("RF : CC1101 not found, or not set up as in the profile", 2) end
      self.queue.clear()
    end
    self.ready = found
    return found
  end

  # Writes the profile and reads it back.
  def setup()
    var main = self.profile[0 .. 0x28]
    var test = self.profile[0x2C .. 0x2E]
    self.port.write(bytes("40"), main)
    self.port.write(bytes("6C"), test)
    if self.profile[0x22] & 1 != 0
      self.port.write(bytes("7E00"), bytes().add(self.pa, 1))      # PATABLE: no carrier and carrier
    else
      self.write_reg(0x3E, self.pa)
    end
    self.changed = false
    return self.port.read(bytes("C0"), 0x29) == main && self.port.read(bytes("EC"), 3) == test
  end

  # The radio ignores other strobes until it is idle. TI has no figure for leaving a calibration; a whole one
  # takes 0.8 ms.
  def idle()
    self.strobe(self.SIDLE)
    var limit = newmota.millis(4)
    while self.read_reg(self.MARCSTATE) != 1
      if newmota.time_reached(limit) return false end
    end
    return true
  end

  # Sends the next packet, or receives.
  def next()
    if !self.alive() || !self.idle() raise "io_error", "CC1101 lost its settings" end
    self.strobe(self.SFRX)
    self.strobe(self.SFTX)
    if self.changed
      self.write_reg(0x0A, 0)
      self.port.write(bytes("4D"), self.profile[0x0D .. 0x0F])
      self.changed = false
    end
    self.sending = nil
    if self.queue.size() == 0
      self.strobe(self.SRX)
      return
    end
    var data = self.queue.pop(0)
    var head = bytes("7F")
    if self.fixed == nil head.add(data.size(), 1) end
    self.port.write(head, data)
    self.strobe(self.STX)
    self.sending = newmota.millis(self.airtime(data.size()) + 100)
  end

  # A reset clears the bits for the calibration.
  def alive()
    return self.read_reg(0x98) == self.profile[0x18]
  end

  # False when the last calibration found no lock: FSCAL1 is 3F, as it may be during a calibration.
  def locked()
    var found = self.read_reg(self.FSCAL1) != 0x3F
    if !found && !self.unlocked log("RF : CC1101 synthesizer has no lock", 2) end
    self.unlocked = !found
    return found
  end

  # Milliseconds, or a little more.
  def airtime(count)
    var p = self.profile
    if self.fixed == nil count += 1 end
    if p[0x08] & 4 != 0 count += 2 end                # checksum
    if p[0x13] & 0x80 != 0 count = 4 * (count / 2 + 1) end      # FEC, padded to a multiple of four
    count += self.PREAMBLE[p[0x13] >> 4 & 7] + (p[0x12] & 3 == 3 ? 4 : 2)
    if p[0x12] & 8 != 0 count *= 2 end                # Manchester
    return int(count * 8 / ((256 + p[0x11]) * (1 << (p[0x10] & 15)) * (26000.0 / 0x10000000))) + 1
  end

  def send(data)
    var count = data.size()
    if !self.ready || self.queue.size() >= 8 ||
       (self.fixed != nil ? count != self.fixed : count == 0 || count > 61)
      return false
    end
    self.queue.push(data)
    self.proceed()
    return self.ready
  end

  def tune(mhz)
    var word = int(mhz / 26.0 * 65536 + 0.5)
    var p = self.profile
    self.mhz = mhz
    p[0x0A] = 0                                       # CHANNR
    p[0x0D] = word >> 16
    p[0x0E] = (word >> 8) & 0xFF
    p[0x0F] = word & 0xFF
    self.changed = true
    self.proceed()
  end

  def rssi()
    if self.ready return super(self).rssi() end
  end

  # Starts what waits, unless a packet is on the air or coming in; then every_50ms() does it.
  def proceed()
    try
      if self.ready && self.sending == nil && self.quiet() self.next() end
    except "io_error"
      self.lost()
    end
  end

  # True when the radio receives or is about to, but had no sync word yet. The state is read last: a
  # packet that ended in between has left the radio idle.
  def quiet()
    if self.read_reg(self.PKTSTATUS) & 8 != 0 return false end
    var state = self.read_reg(self.MARCSTATE)
    return state > 1 && state < 14
  end

  def lost()
    log("RF : CC1101 lost", 2)
    self.ready = false
    self.sending = nil
    self.queue.clear()
  end

  # Looks what the radio did. Returns a received packet with its status bytes.
  def check()
    var state = self.read_reg(self.MARCSTATE)
    if self.sending != nil
      # Sent: the radio receives, or is idle again with the answer.
      if (state == 1 || state > 12 && state < 18) && self.read_reg(self.TXBYTES) == 0
        self.sending = nil
        self.locked()            # only a start from idle calibrates, so this is the one before the packet
      else
        if state == 1 || state == 22 || newmota.time_reached(self.sending)     # 22: FIFO underflow
          log("RF : CC1101 packet not sent", 2)
          self.start()
        end
        return
      end
    end
    if state == 1
      var packet = self.fetch()
      self.next()
      return packet
    elif state == 17 || ((self.changed || self.queue.size() != 0) && self.quiet())   # 17: FIFO overflow
      self.next()
    end
  end

  # The FIFO is empty when the radio dropped a packet with a wrong checksum itself. A packet with
  # another address or too long a length does not end the reception.
  def fetch()
    var count = self.read_reg(self.RXBYTES)
    if count < 3 || count > 64 return end
    var data = self.port.read(bytes("FF"), count)
    if data[count - 1] & 0x80 != 0 && count == (self.fixed != nil ? self.fixed + 2 : data[0] + 3)
      return data
    end
  end

  def every_50ms()
    if !self.ready return end
    var packet
    try
      packet = self.check()
    except "io_error"
      self.lost()
    end
    var on_read = self.on_read
    if packet == nil || on_read == nil return end
    var last = packet.size() - 1
    var level = packet[last - 1]
    on_read({"Data": packet[(self.fixed != nil ? 0 : 1) .. last - 2],
      "RSSI": (level >= 128 ? level - 256 : level) / 2 - 74, "LQI": packet[last] & 0x7F})
  end

  # Sets up a radio that is missing, was reset or receives without a lock (13: calibration is over).
  def every_second()
    if self.asleep return end
    try
      if self.ready && (self.sending != nil ||
         (self.alive() && (self.read_reg(self.MARCSTATE) != 13 || self.locked()))) return end
    except "io_error"
    end
    self.start()
  end

  def sleep()
    if self.asleep return end    # an access would wake the radio
    self.asleep = true
    self.ready = nil
    self.sending = nil
    self.queue.clear()
    self.idle()
    super(self).sleep()
  end

  def deinit()
    self.asleep = true
    self.ready = false
    super(self).deinit()
  end
end
