# Semtech SX1276, SX1277, SX1278 and SX1279 LoRa radios (RFM95W, RFM96W, Ra-01, Ra-02) on hardware
# SPI, written from Semtech's data sheet SX1276/77/78/79, revision 4.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# NSS is the CS: an Output Hi pin or a free one with a pull-up. MISO, MOSI and SCK go to SPI MISO, SPI
# MOSI and SPI CLK, RESET to a free pin; the DIO pins stay open. 3.3 V. Never send without an antenna.
# Not on BK7231N, BK7238 and BK7252, which have no SPI here. Not tested on hardware.
#
# Needs serial_driver.be and serial_reader.be from the serial folder and lora.be first; commands,
# methods and output are described there.
# app.be:       var radio = Sx127x(CS_PIN, RESET_PIN)
#               newmota.add_driver(radio)
# Sx127x(cs, reset, bus); without RESET, nil, the radio is only restarted by its registers.
#
# The power goes out at PA_BOOST, as on nearly all modules: 2 to 17 dBm or 20, 18 and 19 become 17.
# At 20 dBm the radio may send for 1 % of the time only and needs a CurrentLimit of 120 or more.
# SpreadingFactor 6 needs ImplicitHeader, which is the length of the packets then.
#
# From RadioLib, as the data sheet does not have them: the versions 11 and 13 of some modules, and the
# registers 33 and 3B for inverted IQ.

#@ solidify:Sx127x
#@ requires:USE_BERRY_SPI,USE_BERRY_GPIO,USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Sx127x : Lora
  static var NAME = "SX127x"
  static var LIMITS = {"Frequency": [137, 1020], "SpreadingFactor": [6, 12], "OutputPower": [2, 20],
    "CurrentLimit": [0, 240]}

  var tx, rx        # one register

  def init(cs, reset_pin, bus)
    import spi
    self.tx = bytes(-2)
    self.rx = bytes(-2)
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "hz": 4000000})
    super(self).init(reset_pin)
  end

  def put(reg, value)
    self.tx[0] = 0x80 | reg
    self.tx[1] = value
    self.port.write(self.tx)
  end

  def get(reg)
    self.tx[0] = reg
    self.tx[1] = 0
    self.port.transfer(self.tx, self.rx)
    return self.rx[1]
  end

  # 0 sleep, 1 standby, 3 send, 5 receive. Bit 3 selects the registers below 779 MHz.
  def set_mode(mode)
    self.put(0x01, 0x80 | (self.settings["Frequency"] < 779 ? 8 : 0) | mode)
  end

  def setup()
    var version = self.get(0x42)
    if version < 0x11 || version > 0x13 return false end
    var set = self.settings
    self.put(0x01, 0)                       # LoRa can only be selected while the radio sleeps
    self.set_mode(0)
    var word = int(set["Frequency"] * 16384 + 0.5)          # steps of 32 MHz / 2^19
    self.put(0x06, word >> 16)
    self.put(0x07, word >> 8 & 0xFF)
    self.put(0x08, word & 0xFF)
    var power = set["OutputPower"]
    self.put(0x4D, power == 20 ? 0x87 : 0x84)
    self.put(0x09, 0xF0 | (power > 17 ? 15 : power - 2))
    var limit = set["CurrentLimit"]                         # 0 switches the limit off
    self.put(0x0B, limit == 0 ? 0 : 0x20 | (limit < 45 ? 0 : int(limit <= 120 ? (limit - 45) / 5 : (limit + 30) / 10)))
    self.put(0x0C, 0x23)
    self.put(0x0E, 0)                       # packets start at 0 of the FIFO
    self.put(0x0F, 0)
    var spread = set["SpreadingFactor"]
    self.put(0x1D, self.BANDWIDTHS.find(set["Bandwidth"]) << 4 | set["CodingRate4"] - 4 << 1 |
      (set["ImplicitHeader"] != 0 ? 1 : 0))
    self.put(0x1E, spread << 4 | (set["CrcBytes"] != 0 ? 4 : 0))
    self.put(0x26, self.slow() << 3 | 4)
    self.put(0x20, set["PreambleLength"] >> 8)
    self.put(0x21, set["PreambleLength"] & 0xFF)
    self.put(0x31, spread == 6 ? 0xC5 : 0xC3)
    self.put(0x37, spread == 6 ? 0x0C : 0x0A)
    self.put(0x39, set["SyncWord"])
    return self.get(0x39) == set["SyncWord"]
  end

  # Standby with the direction of IQ and the length of the packet.
  def prepare(invert, count)
    self.set_mode(1)
    self.put(0x33, invert ? 0x66 : 0x27)
    self.put(0x3B, invert ? 0x19 : 0x1D)
    self.put(0x22, count)
    self.put(0x0D, 0)
    self.put(0x12, 0xFF)                    # clears the interrupt bits
  end

  def listen()
    var count = self.settings["ImplicitHeader"]
    self.prepare(self.options & 0x20 != 0, count != 0 ? count : 1)
    self.set_mode(5)
  end

  def transmit(data, invert)
    self.prepare(invert, data.size())
    self.port.write(bytes("80"), data)
    self.set_mode(3)
  end

  def check()
    var flags = self.get(0x12)
    if self.sending != nil return flags & 8 != 0 ? true : nil end
    if flags & 0x40 == 0 return nil end
    self.put(0x12, 0xFF)
    if flags & 0x20 != 0 return nil end     # wrong checksum
    var snr = self.get(0x19)
    self.snr = (snr < 128 ? snr : snr - 256) / 4.0
    self.rssi = self.get(0x1A) - (self.settings["Frequency"] < 779 ? 164 : 157) + (self.snr < 0 ? self.snr : 0.0)
    var count = self.settings["ImplicitHeader"]
    if count == 0 count = self.get(0x13) end
    if count == 0 return nil end
    self.put(0x0D, self.get(0x10))
    return self.port.read(bytes("00"), count)
  end

  def alive()
    return self.get(0x01) & 0x87 == 0x85 && self.get(0x39) == self.settings["SyncWord"]
  end
end
