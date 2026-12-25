# CC1101 sub-GHz radio as an on-off keying receiver on hardware SPI, for RF remotes.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The driver only tunes the radio; its demodulated signal leaves on GDO0. Give that pin the RFrecv
# function (USE_RC_SWITCH) and the firmware decodes the remotes: RfReceived, rf_received().
# SI goes to SPI MOSI, SO to SPI MISO, SCLK to SPI CLK, CSn to an Output Hi pin or a free one with
# a pull-up. The module needs a 26 MHz crystal and 3.3 V. Not tested on hardware.
#
# autoexec.be:  load("cc1101.be")  load("app.be")
# app.be:       var radio = Cc1101(CS_PIN, 433.92)   # MHz: 300-348, 387-464 or 779-928
#               radio.tune(868.3)  radio.rssi()  radio.sleep()  radio.start()
#
# A third value selects SPI bus 2. start() returns false when no chip answers.
#
# Registers follow TI's data sheet SWRS061I and, for on-off keying, design note SWRA215E.
# FSCTRL1, FSCAL3 and FSCAL0 are the usual SmartRF Studio values, which TI's documents leave out.

#@ solidify:Cc1101
#@ requires:USE_BERRY_SPI

class Cc1101
  static var SRES = 0x30
  static var SRX = 0x34
  static var SIDLE = 0x36
  static var SPWD = 0x39
  static var VERSION = 0xF1
  static var RSSI = 0xF4
  # Register and value pairs.
  static var SETUP = bytes(
    "020D" +              # IOCFG0: asynchronous serial data on GDO0
    "0347" +              # FIFOTHR: receive filter of 325 kHz or less, as are TEST2 and TEST1
    "0832" +              # PKTCTRL0: asynchronous serial mode, no CRC, endless packet
    "0B06" +              # FSCTRL1: intermediate frequency 152 kHz
    "1058" + "1193" +     # MDMCFG4, MDMCFG3: 325 kHz filter, 10 kBaud, so 12.5 us steps
    "1230" +              # MDMCFG2: on-off keying, no sync word
    "1818" +              # MCSM0: calibrate from idle to receive
    "1934" +              # FOCCFG: no frequency offset compensation, which this modulation lacks
    "1B04" + "1C00" + "1D92" +    # AGCCTRL2 to 0
    "21B6" +              # FREND1
    "23E9" + "261F" +     # FSCAL3, FSCAL0
    "2C81" + "2D35")      # TEST2, TEST1

  var port, mhz

  def init(cs, mhz, bus)
    import spi
    self.mhz = mhz != nil ? mhz : 433.92
    self.port = spi.device({"cs": cs, "bus": bus != nil ? bus : 1})
    self.start()
  end

  def strobe(command)
    var frame = bytes(-1)
    frame[0] = command
    self.port.write(frame)
  end

  def write_reg(register, value)
    var frame = bytes(-2)
    frame[0] = register
    frame[1] = value
    self.port.write(frame)
  end

  # Status registers have 0xC0 added to their address, configuration registers 0x80.
  def read_reg(register)
    var frame = bytes(-1)
    frame[0] = register
    return self.port.read(frame, 1)[0]
  end

  # Resets the radio, also from sleep, and receives.
  def start()
    self.strobe(self.SIDLE)    # the chip select wakes the crystal, which takes about 0.3 ms
    newmota.delay(2)
    self.strobe(self.SRES)
    newmota.delay(2)
    var version = self.read_reg(self.VERSION)
    if version == 0 || version == 0xFF
      log("RF : CC1101 not found")
      return false
    end
    var at = 0
    while at < self.SETUP.size()
      self.port.write(self.SETUP[at .. at + 1])
      at += 2
    end
    self.tune(self.mhz)
    return true
  end

  # Receives on another frequency in MHz.
  def tune(mhz)
    var word = int(mhz / 26.0 * 65536 + 0.5)
    self.mhz = mhz
    self.strobe(self.SIDLE)
    self.write_reg(0x0D, word >> 16)
    self.write_reg(0x0E, (word >> 8) & 0xFF)
    self.write_reg(0x0F, word & 0xFF)
    self.strobe(self.SRX)
  end

  # Signal strength in dBm.
  def rssi()
    var value = self.read_reg(self.RSSI)
    return (value >= 128 ? value - 256 : value) / 2 - 74
  end

  # Lowest power until start().
  def sleep()
    self.strobe(self.SIDLE)
    self.strobe(self.SPWD)
  end

  def deinit()
    if self.port != nil self.port.close() end
  end
end
