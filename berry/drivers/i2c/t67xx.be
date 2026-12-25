# Telaire T6703 and T6713 CO2 sensors on I2C, written from Amphenol's application note AAS-916-142A.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware. Supply 5 V.
# app.be:       var co2 = T67xx()
#               newmota.add_driver(co2)
# T67xx(addr, name); address 0x15 unless another one was programmed.
#
# SENSOR: "T67XX" with CarbonDioxide in ppm, every 15 s from 2 minutes after the start on. While the
# sensor reports an error, a restart, its warm-up or a calibration, there is no value. Tasmota also
# shows that status as text, which the sensor module cannot hold; co2.status has its number, see
# the constants below.
#
# The driver neither resets the sensor nor switches its self-calibration on, both of which Tasmota
# does at every start. These calls change the sensor and return true when it has confirmed them:
#   co2.set_abc(true)        self-calibration on or off. It needs outdoor air once a week.
#   co2.calibrate(true)      calibrate now in outdoor air, about 6 minutes; false stops it
#
# The sensor is taken when it answers with its firmware version. CST816 touch controllers use the
# same address.

#@ solidify:T67xx
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class T67xx : I2C_Sensor
  static var ADDR = 0x15
  static var NAME = "T67XX"
  static var WARM_UP = 120       # seconds until the values are right
  # Bits of the status.
  static var ERROR = 1, FLASH_ERROR = 2, CALIBRATION_ERROR = 4, REBOOT = 0x400, WARMING = 0x800,
    CALIBRATING = 0x8000

  var status        # last status, nil until read

  def fields(sensor)
    return {"CarbonDioxide": sensor.CO2}
  end

  # Modbus without address and checksum: asks for one register. The answer needs up to 10 ms.
  def ask(low)
    var request = bytes("13000001")
    request[1] = low
    return self.wire.write_bytes(self.addr, 0x04, request)
  end

  # The register, or nil. A sensor that has no answer yet sends zeros.
  def reply()
    var raw = self.receive(4)
    return raw != nil && (raw >> 16) & 0xFFFF == 0x0402 ? raw & 0xFFFF : nil
  end

  def identify()
    if !self.ask(0x89) return false end
    self.pause(10)
    var version = self.reply()
    return version != nil && version != 0 && version != 0xFFFF
  end

  def setup() return self.WARM_UP * 1000 end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.ask(0x8A) ? 10 : nil
    end
    var value = self.reply()
    if value == nil return nil end
    if self.phase == 1
      self.status = value
      if value != 0
        self.phase = 0
        self.clear()
        return 5000
      end
      self.phase = 2
      return self.ask(0x8B) ? 10 : nil
    end
    self.phase = 0
    self.values["CarbonDioxide"] = value
    self.publish()
    return 14500
  end

  # Switches one of the sensor's functions and compares the echo.
  def switch(low, on)
    if self.wire == nil return false end
    self.phase = 0                                 # an answer not fetched yet is lost
    var request = bytes("03000000")
    request[1] = low
    if on request[2] = 0xFF end
    if !self.wire.write_bytes(self.addr, 0x05, request) return false end
    self.pause(10)
    if self.wire._request_from(self.addr, 5) != 5 || self.wire._read() != 0x05 return false end
    for i : 0 .. 3
      if self.wire._read() != request[i] return false end
    end
    return true
  end

  def set_abc(on) return self.switch(0xEE, on) end

  def calibrate(on) return self.switch(0xEC, on) end
end
