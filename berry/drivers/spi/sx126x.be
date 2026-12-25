# Semtech SX1262 LoRa radio on hardware SPI, written from Semtech's data sheet SX1261/2, revision 1.2.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# NSS is the CS: an Output Hi pin or a free one with a pull-up. MISO, MOSI and SCK go to SPI MISO, SPI
# MOSI and SPI CLK, NRESET and BUSY to free pins; DIO1 stays open. 3.3 V. Never send without an
# antenna. Not on BK7231N, BK7238 and BK7252, which have no SPI here. Not tested on hardware.
#
# Needs serial_driver.be and serial_reader.be from the serial folder and lora.be first; commands,
# methods and output are described there.
# app.be:       var radio = Sx126x(CS_PIN, RESET_PIN, BUSY_PIN)
#               newmota.add_driver(radio)
# Sx126x(cs, reset, busy, bus, tcxo): tcxo is the supply of the oscillator at DIO3 in V, 1.6 when left
# out as in Tasmota; 0 for a module with a plain crystal. With the wrong one the radio is not found.
#
# As in Tasmota, DIO2 switches the antenna and the radio uses its DC-DC converter: both need a module
# that is wired so, as nearly all are. The power is -9 to 22 dBm.
#
# The chip has 16 bits for the sync word: 12 is written as 1424 and 34 as 3444, as the data sheet
# shows, and other values in the same way.

#@ solidify:Sx126x
#@ requires:USE_BERRY_SPI,USE_BERRY_GPIO,USE_SERIAL,USE_MQTT,USE_BERRY_DRIVERS

class Sx126x : Lora
  static var NAME = "SX126x"
  static var LIMITS = {"Frequency": [150, 960], "SpreadingFactor": [5, 12], "OutputPower": [-9, 22],
    "CurrentLimit": [0, 140]}
  static var WIDTHS = bytes("00080109020A03040506")         # codes for BANDWIDTHS
  static var VOLTS = [1.6, 1.7, 1.8, 2.2, 2.4, 2.7, 3.0, 3.3]

  var busy, tcxo
  var tx, rx        # the query of the interrupt bits, which every_50ms() repeats

  def init(cs, reset_pin, busy, bus, tcxo)
    import gpio
    import spi
    self.busy = busy
    self.tcxo = tcxo != nil ? tcxo : 1.6
    self.tx = bytes("12000000")
    self.rx = bytes(-4)
    gpio.pin_mode(busy, gpio.INPUT)
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1, "hz": 4000000})
    super(self).init(reset_pin)
  end

  # The radio takes a command only while BUSY is low. The longest wait is the calibration.
  def wait()
    import gpio
    if gpio.digital_read(self.busy) == 0 return end
    var until = newmota.millis(20)
    while gpio.digital_read(self.busy) != 0
      if newmota.time_reached(until) raise "io_error", "SX126x busy" end
    end
  end

  # Sends a command in hex, and data behind it.
  def put(command, data)
    self.wait()
    if data != nil self.port.write(bytes(command), data) else self.port.write(bytes(command)) end
  end

  # Returns count bytes of the answer to a command; one byte of status comes before them.
  def get(command, count)
    self.wait()
    return self.port.read(bytes(command), count)
  end

  def get_register(address) return self.get(f"1D{address:04X}00", 1)[0] end
  def set_register(address, value) self.put(f"0D{address:04X}{value:02X}") end

  def sync_word()
    var word = self.settings["SyncWord"]
    return f"{word & 0xF0 | 4:02X}{(word & 15) << 4 | 4:02X}"
  end

  def setup()
    var set = self.settings
    self.put("8000")                        # standby
    var volts = self.VOLTS.find(self.tcxo)
    if volts != nil self.put(f"97{volts:02X}000140") end    # the oscillator needs up to 5 ms
    self.put("070000")                      # clears the error of the start without oscillator
    self.put("897F")                        # calibrates everything
    self.put("9601")                        # DC-DC converter
    self.put("9D01")                        # DIO2 is high while sending
    self.put("8A01")                        # LoRa
    var mhz = set["Frequency"]
    self.put(f"98{int(mhz - 5) / 4:02X}{int(mhz + 5) / 4 + 1:02X}")         # image, in steps of 4 MHz
    self.put(f"86{int(mhz * 1048576):08X}")                                 # steps of 32 MHz / 2^25
    self.put("9504070001")                  # power amplifier of the SX1262
    self.put(f"8E{set['OutputPower'] & 0xFF:02X}04")        # ramp of 200 us
    self.set_register(0x08E7, int(set["CurrentLimit"] / 2.5))
    self.set_register(0x08D8, self.get_register(0x08D8) | 0x1E)             # data sheet 15.2
    self.put("8F0000")                      # packets start at 0 of the buffer
    self.put(f"8B{set['SpreadingFactor']:02X}{self.WIDTHS[self.BANDWIDTHS.find(set['Bandwidth'])]:02X}{set['CodingRate4'] - 4:02X}{self.slow():02X}")
    var modulation = self.get_register(0x0889)                              # data sheet 15.1
    self.set_register(0x0889, set["Bandwidth"] == 500 ? modulation & 0xFB : modulation | 4)
    self.put("080043000000000000")          # sent, received and wrong checksum
    self.put("0D0740" + self.sync_word())
    if self.get("1700", 2)[1] & 0x20 != 0 return false end                  # the oscillator does not start
    return self.get("1D074000", 2).tohex() == self.sync_word()
  end

  # Standby with the direction of IQ and the length of the packet.
  def prepare(invert, count)
    var set = self.settings
    self.put("8000")
    var implicit = set["ImplicitHeader"] != 0 ? "01" : "00"
    self.put(f"8C{set['PreambleLength']:04X}{implicit}{count:02X}" + (set["CrcBytes"] != 0 ? "01" : "00") + (invert ? "01" : "00"))
    var polarity = self.get_register(0x0736)                                # data sheet 15.4
    self.set_register(0x0736, invert ? polarity & 0xFB : polarity | 4)
    self.put("02FFFF")                      # clears the interrupt bits
  end

  def listen()
    var count = self.settings["ImplicitHeader"]
    self.prepare(self.options & 0x20 != 0, count != 0 ? count : 255)
    self.put("82FFFFFF")
  end

  def transmit(data, invert)
    self.prepare(invert, data.size())
    self.put("0E00", data)
    self.put("83000000")
  end

  def check()
    self.wait()
    self.port.transfer(self.tx, self.rx)
    var flags = self.rx.get(2, -2)
    if self.sending != nil return flags & 1 != 0 ? true : nil end
    if flags & 2 == 0 return nil end
    var place = self.get("1300", 2)         # length and start
    var level = self.get("1400", 2)
    self.rssi = level[0] / -2.0
    self.snr = level.geti(1, 1) / 4.0
    var data                                # none with a wrong checksum
    if flags & 0x40 == 0 && place[0] > 0 data = self.get(f"1E{place[1]:02X}00", place[0]) end
    self.put("02FFFF")
    return data
  end

  def alive()
    return self.get("C0", 1)[0] & 0x70 == 0x50
  end
end
