# Diodes AP33772S USB Power Delivery sink controller on I2C, written from Diodes' data sheet
# DS46176 and its EVB user guide, revision 2.0.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       var pd = Ap33772s()
#               newmota.add_driver(pd)
# Ap33772s(addr, name); the address is always 0x52.
#
# SENSOR: "AP33772S" with Voltage, Current, Power and Temperature of its output, every second.
#
# The driver changes neither voltage nor output by itself, at the start or later. CHECK WHAT IS
# CONNECTED BEFORE ASKING FOR MORE THAN 5 V:
#   pd.sources()               what the power supply offers, a list of maps
#   pd.request(3)              highest voltage and current of offer 3
#   pd.request(6, 9.5, 2)      9.5 V and up to 2 A from offer 6, which must cover both
#   pd.set_voltage(12, 1.5)    the same from the first offer that covers both
#   pd.set_output(true)        output on; false off, nil as the chip decides
# request() and set_voltage() return false and send nothing when no offer covers the values.
#   PDVoltage 12000    PDCurrent 1500    PDOutput 0, 1 or 2
# are the same in mV and mA with Tasmota's commands; without a value they tell the present one.
#
# An adjustable voltage, unlike a fixed one, has to be asked for again and again. The driver does so
# every second until the chip restarts, reports new offers, a refusal or a protection fault, or
# stops answering. It then does not ask again by itself.
#
# The chip has no ID; it is taken by the version in SYSTEM and a possible UVPTHR. RV-3028, ENS160
# and TOF10120 use the same address. The driver reads STATUS, which clears it and the INT pin.
#
# Not confirmed: how soon a request has to be repeated. Tasmota does it every 0.25 s.

#@ solidify:Ap33772s
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ap33772s : I2C_Sensor
  static var ADDR = 0x52
  static var NAME = "AP33772S"

  var message       # request to repeat, nil for none
  var asked         # a request waits for its result
  var volts         # requested voltage, for PDCurrent
  var amps          # of PDCurrent

  def init(addr, name)
    self.asked = false
    self.amps = 3
    super(self).init(addr, name)
    if self.wire == nil return end
    newmota.add_cmd("PDVoltage", / cmd, idx, payload -> self.command_voltage(payload))
    newmota.add_cmd("PDCurrent", / cmd, idx, payload -> self.command_current(payload))
    newmota.add_cmd("PDOutput", / cmd, idx, payload -> self.command_output(payload))
  end

  def fields(sensor)
    return {"Voltage": sensor.VOLTAGE, "Current": sensor.CURRENT, "Power": sensor.POWER,
      "Temperature": sensor.TEMPERATURE}
  end

  def identify()
    var system = self.wire.read(self.addr, 0x06, 1)
    var threshold = self.wire.read(self.addr, 0x17, 1)
    return system != nil && system & 0xFC == 0x10 &&
      threshold != nil && threshold >= 1 && threshold <= 3
  end

  def drop_request()
    self.message = nil
    self.asked = false
    self.volts = nil
  end

  # The chip is silent, and may have another power supply or load when it is back.
  def clear()
    self.drop_request()
    super(self).clear()
  end

  # Offer 1 to 7 up to 21 V, 8 to 13 above, or nil. min is nil when the chip does not tell it.
  # amps is a lower bound of the current; 1 also stands for less.
  def source(index)
    var word = self.wire.read(self.addr, 0x20 + index, -2)
    if word == nil || word & 0x8000 == 0 return nil end
    var step = index < 8 ? 0.1 : 0.2
    var high = (word & 0xFF) * step
    var low
    if word & 0x4000
      var code = (word >> 8) & 3
      low = code == 1 ? (index < 8 ? 3.3 : 15.0) : code == 2 ? (index < 8 ? 5.0 : 20.0) : nil
    else
      low = high
    end
    var amps = (word >> 10) & 15                   # 15 is 5 A, not 4.75 A
    return {"index": index, "adjustable": word & 0x4000 != 0, "min": low, "max": high,
      "amps": amps == 15 ? 5.0 : 1 + amps * 0.25}
  end

  def sources()
    var offers = []
    for i : 1 .. 13
      var offer = self.source(i)
      if offer != nil offers.push(offer) end
    end
    return offers
  end

  static def covers(offer, volts, amps)
    return offer["min"] != nil && volts > offer["min"] - 0.01 && volts < offer["max"] + 0.01 &&
      amps > 0 && amps < offer["amps"] + 0.01
  end

  def request(index, volts, amps)
    var offer = index >= 1 && index <= 13 ? self.source(index) : nil
    if offer == nil return false end
    if volts == nil volts = offer["max"] end
    if amps == nil amps = offer["amps"] end
    if !self.covers(offer, volts, amps) return false end
    # Volts in steps of 0.1 or 0.2 V, amperes in steps of 0.25 A from 1 to 4.5 A, then 5 A.
    var message = index << 12
    var step = int((amps - 1) * 4 + 0.01)
    if amps > 4.99 step = 15 elif step > 14 step = 14 end
    if step > 0 message |= step << 8 end
    if offer["adjustable"] message |= int(volts * (index < 8 ? 10 : 5) + 0.5) end
    self.wire.read(self.addr, 0x01, 1)             # forget what happened before
    if !self.write16LE(0x31, message) return false end
    self.message = offer["adjustable"] ? message : nil
    self.asked = true
    self.volts = volts
    return true
  end

  # Fixed offers first: they need no repetition.
  def set_voltage(volts, amps)
    if amps == nil amps = 1 end
    var offers = self.sources()
    for adjustable : [false, true]
      for offer : offers
        if offer["adjustable"] == adjustable && self.covers(offer, volts, amps)
          return self.request(offer["index"], volts, amps)
        end
      end
    end
    return false
  end

  def set_output(state)
    return self.wire.write(self.addr, 0x06, state == nil ? 0x10 : state ? 0x12 : 0x11, 1)
  end

  def measure()
    var state = self.wire.read(self.addr, 0x01, 1)
    var voltage = self.wire.read(self.addr, 0x11, -2)
    var current = self.wire.read(self.addr, 0x12, 1)
    var temperature = self.wire.read(self.addr, 0x13, 1)
    if state == nil || voltage == nil || current == nil || temperature == nil ||
      !self.identify() return nil end
    if state & 0x78 != 0
      log(f"PD: output off, protection 0x{state & 0x78:02x}", 2)
      self.drop_request()
    elif state & 0x05 != 0                         # started, or new offers
      self.drop_request()
    end
    self.follow()
    voltage *= 0.08
    current *= 0.024
    self.values["Voltage"] = voltage
    self.values["Current"] = current
    self.values["Power"] = voltage * current
    self.values["Temperature"] = temperature
    self.publish()
    return 1000
  end

  # Looks for the result of a request and repeats that of an adjustable voltage.
  def follow()
    if self.asked
      var result = self.wire.read(self.addr, 0x33, 1)
      if result == nil || result & 7 == 0 return end                   # still busy
      self.asked = false
      if result & 7 != 1
        log(f"PD: request failed, code {result & 7}", 2)
        self.drop_request()
      end
    end
    if self.message != nil && self.write16LE(0x31, self.message) self.asked = true end
  end

  static def answer(done)
    if done newmota.resp_cmnd_done() else newmota.resp_cmnd_failed() end
  end

  def command_voltage(payload)
    if payload == ""
      var raw = self.wire.read(self.addr, 0x11, -2)
      newmota.resp_cmnd_str(raw != nil ? str(raw * 80) : "")
      return
    end
    self.answer(self.set_voltage(int(payload) / 1000.0, self.amps))
  end

  # Holds for the next PDVoltage, and at once while a requested voltage lasts.
  def command_current(payload)
    if payload == ""
      var raw = self.wire.read(self.addr, 0x12, 1)
      newmota.resp_cmnd_str(raw != nil ? str(raw * 24) : "")
      return
    end
    var amps = int(payload) / 1000.0
    var done = amps > 0 && (self.volts == nil || self.set_voltage(self.volts, amps))
    if done self.amps = amps end
    self.answer(done)
  end

  # 2 switches over, as in Tasmota. An output the chip decides about counts as on.
  def command_output(payload)
    var system = self.wire.read(self.addr, 0x06, 1)
    if system == nil return self.answer(false) end
    var on = system & 3 != 1
    if payload != ""
      on = payload == "2" ? !on : payload == "1"
      if !self.set_output(on) return self.answer(false) end
    end
    newmota.resp_cmnd_str(on ? "ON" : "OFF")
  end

  # Berry calls deinit() again when it frees the instance. A newer one may own the commands by then.
  def deinit()
    if self.sensor == nil || self.wire == nil return end
    newmota.remove_cmd("PDVoltage")
    newmota.remove_cmd("PDCurrent")
    newmota.remove_cmd("PDOutput")
    self.wire = nil
    super(self).deinit()
  end
end
