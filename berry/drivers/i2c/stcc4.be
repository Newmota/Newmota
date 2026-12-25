# Sensirion STCC4 CO2 sensor on I2C, written from Sensirion's data sheet, version 1.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       var co2 = Stcc4()
#               newmota.add_driver(co2)
# Stcc4(addr, name); address 0x64, or 0x65 with the ADDR pin at VDD.
#
# SENSOR: "STCC4" with CarbonDioxide in ppm, Temperature, Humidity and DewPoint, every 5 s from 20 s
# after the start on, for which a new sensor shows a fixed 390 ppm. The CO2 value is right after an
# hour of operation at most, a new sensor's after 12 hours and a visit to outdoor air.
# Temperature and humidity come from an SHT4x connected to the STCC4. Without one the sensor returns
# 25 °C and 50 %, which the driver leaves out.
#
#   co2.set_rht(21.5, 40)      temperature and humidity for the compensation, without an SHT4x
#   co2.set_pressure(980)      air pressure in hPa, 1013 by default; the sensor loses both without
#                              power, the driver sends them again
#   co2.calibrate(420)         STORED IN THE SENSOR for good: the air has so many ppm now. Let it
#                              measure for 30 s before. The log shows the correction.
#   co2.factory_reset()        forgets every calibration
#
# The sensor is taken by its product ID, or by the checksums of its values while it measures. Each
# of these questions is a write of one byte for another chip at the address. A measurement that runs
# already goes on, and deinit() does not end it: a restart in the first hour would delay the
# self-calibration, and a stopped sensor is silent for 1.2 s.
#
# Not confirmed: that a sensor without an SHT4x returns exactly the defaults.

#@ solidify:Stcc4
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Stcc4 : I2C_Sensor
  static var ADDR = 0x64
  static var NAME = "STCC4"
  static var WARM_UP = 20        # seconds after the start with a fixed value

  var running       # the sensor measured already when it was found
  var pressure      # raw values to be kept, or nil
  var rht
  var order         # command for the idle sensor with its values, or nil
  var tries         # reads in a row without an answer

  def fields(sensor)
    return {"CarbonDioxide": sensor.CO2, "Temperature": sensor.TEMPERATURE,
      "Humidity": sensor.HUMIDITY, "DewPoint": sensor.TEMPERATURE}
  end

  def fetch(code, count)
    if !self.send_words(code) return nil end
    self.pause(1)
    return self.receive_words(count)
  end

  def identify()
    self.running = false
    var data = self.fetch(0x365B, 2)
    if data != nil return data.get(0, -4) == 0x0901018A end
    self.running = self.fetch(0xEC05, 4) != nil
    return self.running
  end

  def setup()
    self.tries = 0
    if !self.running && !self.send_words(0x218B) return nil end
    self.pause(1)
    if self.pressure != nil && !self.send_words(0xE016, [self.pressure]) return nil end
    self.pause(1)
    if self.rht != nil && !self.send_words(0xE000, self.rht) return nil end
    return self.WARM_UP * 1000
  end

  def measure()
    if self.phase > 0 return self.carry_out() end
    if self.order != nil
      self.phase = 1
      self.clear()
      return self.send_words(0x3F86) ? 1250 : nil  # stop; silent for 1.2 s
    end
    var data = self.fetch(0xEC05, 4)
    if data == nil
      self.tries += 1                              # nothing new yet, or stopped by a reset
      return self.tries < 5 ? 250 : nil
    end
    self.tries = 0
    var co2 = self.signed(data.get(0, -2), 16)
    self.values["CarbonDioxide"] = co2 != 0x7FFF ? co2 : nil
    var temperature = data.get(2, -2)
    var humidity = data.get(4, -2)
    # What was sent or preset is no measurement.
    if self.rht != nil || (temperature == 26214 && humidity == 29360)
      self.values["Temperature"] = nil
      self.values["Humidity"] = nil
      self.values["DewPoint"] = nil
      self.publish()
    else
      humidity = humidity * 125 / 65535.0 - 6
      self.climate(temperature * 175 / 65535.0 - 45, humidity > 0 ? humidity : 0)
    end
    return 5000
  end

  # Sends the command for the idle sensor, reads its result and lets it measure again.
  def carry_out()
    if self.phase == 1
      self.phase = 2
      return self.send_words(self.order[0], self.order[1]) ? 100 : nil
    end
    var data = self.receive_words(1)
    var result = data != nil ? data.get(0, -2) : 0xFFFF
    if result == 0xFFFF
      log("STCC4: command failed", 2)
    elif self.order[1] != nil
      log(f"STCC4: calibrated, correction {result - 32768} ppm", 2)
    end
    self.order = nil
    self.phase = 0
    self.running = false
    return self.setup()
  end

  def set_pressure(hpa)
    if self.wire == nil return false end
    self.pressure = int(hpa * 50)
    return self.send_words(0xE016, [self.pressure])
  end

  def set_rht(temperature, humidity)
    if self.wire == nil return false end
    self.rht = [int((temperature + 45) * 65535.0 / 175 + 0.5),
      int((humidity + 6) * 65535.0 / 125 + 0.5)]
    return self.send_words(0xE000, self.rht)
  end

  def calibrate(ppm) self.order = [0x362F, [ppm]] end

  def factory_reset() self.order = [0x3632, nil] end
end
