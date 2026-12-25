# Hi-Link LD24xx radars on a UART: LD2401, LD2402, LD2410, LD2411, LD2412, LD2420 (presence) and
# LD2451 (vehicles). The driver finds out the model and the baud rate.
# Copyright (C) 2024 Christian Baars
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Derived from serial_ld24xx.be for Tasmota in https://github.com/Staars/berry-examples, which ran on
# all seven models. This driver has not run on hardware yet, with none of them.
#
# The radar's TX goes to rx, its RX to tx. Supply as the model needs, signals 3.3 V.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var radar = Ld24xx(RX_PIN, TX_PIN)
#               newmota.add_driver(radar)
#               radar.on_state = def (state) print("presence", state) end      # optional
#
# on_state gets each change at once: 0 nobody, 1 moving, 2 still, 3 both; from an LD2420 0 or 1, from
# an LD2451 the number of targets.
#
# Ld24xx(rx, tx, name, baud): SENSOR has the model's name, or name, which a second radar of the same
# model needs. The driver tries baud first, else 115200, then 256000 and 115200 in turn.
# The sensor is added with the first report, when the model is known, and takes only its fields:
#   all others   MovingDistance, StaticDistance in m, MovingEnergy, StaticEnergy from 0 to 100;
#                LD2410 also Distance (detected), LD2412 also Light (0 to 255, only in engineering mode)
#   LD2420       Distance in m, Presence
#   LD2451       Targets; of the nearest one Distance in m, Angle in degrees, Speed in km/h, Direction
#                (1 approaching, 0 moving away) and SNR
# The energies of all gates, up to 26, and all targets are in LD2Get: 32 fields are all there is for
# the sensors of all scripts.
#
# Commands, for the radar created last. All but LD2Get and LD2EngMode write the radar's flash; the
# first three show the settings when they get no value:
#   LD2Duration 5              seconds until nobody is reported, and all 8 gates; 0 is a factory reset
#   LD2MovingSens 50,50,40     sensitivity from 0 to 100, from gate 0 on
#   LD2StaticSens 0,0,40
#   LD2DistRes 1               distance of a gate, from the radar's next start on; LD2410: 0 is 0.75 m,
#                              1 is 0.2 m
#   LD2EngMode 1               energy of every gate, until 0 or a restart of the radar
#   LD2Get                     the last report with all gates or targets; distances in cm, LD2451 in m
#
# To find the model, the driver opens the radar's configuration mode for about a second, at the start
# and again after 10 s without a report. The radar reports nothing meanwhile. No setting is written; an
# LD2420 is switched to reports with energies, as it sends text otherwise.
#
# Hi-Link's protocol documents confirm the reports and commands of the LD2410 (V1.02, LD2410C V1.09),
# the reports of the LD2412 (V1.05), LD2420 and LD2451 (V1.03), and the model numbers of LD2412 and
# LD2451. Known only from the Tasmota driver, or different in the document:
#   LD2401       6 gates; V1.00 has the LD2410's report, and its model number too
#   LD2402       all; no document read. Tasmota's driver for it reads other reports
#   LD2411       all; the LD2411-S (V1.01) has other reports and the LD2410's model number
#   LD2412       13 gates, V1.05 has 14; V1.05 has other commands for the settings
#   LD2420       the settings commands are not in the document
#   LD2451       Direction: V1.03 contradicts itself, captures published for ESPHome agree with this;
#                the settings commands are not in it

#@ solidify:Ld24xx
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ld24xx : Serial_Sensor
  # Model number: name, gates, place of the first moving and still energy and of the light in a report.
  static var MODELS = {
    0x0100: ["LD2410", 9, 19, 28, 37],
    0x2401: ["LD2401", 6, 17, 23, 0],
    0x2402: ["LD2402", 8, 17, 25, 0],
    0x2411: ["LD2411", 6, 17, 23, 0],
    0x2412: ["LD2412", 13, 17, 31, 45],
    0x2420: ["LD2420", 16, 9, 0, 0],
    0x2451: ["LD2451", 0, 0, 0, 0]}

  var on_state      # function that gets the new state, or nil
  var state         # nil until the first report
  var name          # given name, or nil
  var rx, tx, baud
  var model         # number in MODELS, nil until known
  var last          # last report
  var fresh         # true when a report came since the last second
  var parameters    # gates, sensitivities and duration, as the radar sends them; nil without them
  var detecting     # true until the radar has told its model
  var queue         # commands still to send; the first one waits for its answer
  var tries         # how often the first command was sent
  var wait          # ticks until its answer is overdue, or until a restart is over

  # Without the base's init(), which would add the sensor now.
  def init(rx, tx, name, baud)
    import global
    self.rx = rx
    self.tx = tx
    self.name = name
    self.baud = baud != nil ? baud : 115200
    self.values = {}
    self.last = bytes(56)
    self.missed = 0
    self.wait = 0
    self.open()
    newmota.add_cmd("LD2Duration", / cmd, idx, payload -> self.set_duration(payload))
    newmota.add_cmd("LD2MovingSens", / cmd, idx, payload -> self.set_sensitivity(2, payload))
    newmota.add_cmd("LD2StaticSens", / cmd, idx, payload -> self.set_sensitivity(11, payload))
    newmota.add_cmd("LD2EngMode", / cmd, idx, payload -> self.set_engineering(payload))
    newmota.add_cmd("LD2DistRes", / cmd, idx, payload -> self.set_resolution(payload))
    newmota.add_cmd("LD2Get", / -> self.show_report())
    global.ld24xx = self               # the commands are this instance's; see deinit()
    self.detect()
  end

  def open()
    self.buf = bytes(64)
    self.port = serial(self.rx, self.tx, self.baud)
  end

  def fields(sensor)
    if self.model == 0x2420 return {"Distance": sensor.DISTANCE, "Presence": sensor.COUNT} end
    if self.model == 0x2451
      return {"Targets": sensor.COUNT, "Distance": sensor.DISTANCE, "Angle": sensor.COUNT,
              "Speed": sensor.COUNT, "Direction": sensor.COUNT, "SNR": sensor.COUNT}
    end
    var fields = {"MovingDistance": sensor.DISTANCE, "StaticDistance": sensor.DISTANCE,
                  "MovingEnergy": sensor.COUNT, "StaticEnergy": sensor.COUNT}
    if self.model == 0x0100 fields["Distance"] = sensor.DISTANCE end
    if self.model == 0x2412 fields["Light"] = sensor.COUNT end
    return fields
  end

  # Commands. The radar takes them only between FF and FE. A command is its low byte and its values.

  def detect()
    self.detecting = true
    self.queue = [bytes("FF0100"), bytes("A0"), bytes("FE")]
    self.tries = 0
    self.send()
  end

  def configure(commands)
    var idle = self.queue.size() == 0 && self.wait == 0
    self.queue.push(bytes("FF0100"))
    for command : commands
      self.queue.push(command)
    end
    self.queue.push(bytes("FE"))
    if idle self.send() end
  end

  def send()
    var command = self.queue[0]
    var data = bytes("FDFCFBFA")
    data.add(command.size() + 1, 2)
    data.add(command[0], 2)
    if command.size() > 1 data .. command[1 ..] end
    data .. bytes("04030201")
    self.port.write(data)
    self.tries += 1
    self.wait = 10
  end

  # The first command is over, answered or not. FE is the last one, so it is always sent.
  def next()
    self.queue.pop(0)
    self.tries = 0
    self.wait = 0
    if self.queue.size() > 0 self.send() end
  end

  def every_100ms()
    self.poll()
    if self.wait == 0 return end
    self.wait -= 1
    if self.wait > 0 return end
    if self.queue.size() == 0          # restarted
      self.detect()
      return
    end
    var command = self.queue[0][0]
    if self.tries < 3 && command >= 0xFE
      self.send()
    elif command == 0xFF && self.detecting
      self.port.close()
      self.baud = self.baud == 256000 ? 115200 : 256000
      self.open()
      self.detect()
    else
      log("LD2: no answer to command " + self.queue[0][0 .. 0].tohex(), self.detecting ? 3 : 2)
      if command == 0xFF
        self.queue.clear()
        self.tries = 0
      else
        if command == 0xA0 self.ask_version() end
        self.next()
      end
    end
  end

  # An LD2420 has no model number, only a version text.
  def ask_version()
    self.queue.insert(1, bytes("00"))
  end

  # The answer repeats the command with a second byte of 1, then has a status, 0 for success.
  def answer(buf, at, count)
    if self.queue.size() == 0 || self.tries == 0 || buf[at + 6] != self.queue[0][0] ||
       buf[at + 7] != 1 || count < 14 return end
    var command = buf[at + 6]
    if buf.get(at + 8, 2) != 0
      log("LD2: command " + self.queue[0][0 .. 0].tohex() + " refused", self.detecting ? 3 : 2)
      if command == 0xA0 self.ask_version() end
    elif command == 0xA0
      import string
      var model = count == 22 ? buf.get(at + 10, 2) : 0
      if self.MODELS.contains(model)
        self.found(model, string.format("V%x.%02x.%08x", buf[at + 13], buf[at + 12],
                                        buf.get(at + 14, 4)))
        self.queue.insert(1, bytes("61"))
        self.queue.insert(1, bytes("A50100"))
      else
        log(string.format("LD2: unknown model %04x", model), 2)
        self.ask_version()
      end
    elif command == 0x00
      self.found(0x2420, buf[at + 12 .. at + count - 5].asstring())
      self.queue.insert(1, bytes("12000004000000"))         # reports with energies
    elif command == 0xA5
      log("LD2: MAC " + buf[at + 10 .. at + 15].tohex(), 3)
    elif command == 0x61 && count == 38 && buf[at + 11] == 8
      self.parameters = buf[at + 12 .. at + 33]
    elif command == 0xA3
      self.queue.clear()
      self.wait = 20                   # until it runs again
      return
    end
    self.next()
  end

  def found(model, version)
    log("LD2: found " + self.MODELS[model][0] + " " + version, model == self.model ? 3 : 2)
    self.detecting = false
    if model == self.model return end
    self.model = model
    self.parameters = nil
    if self.sensor != nil self.sensor.remove() end
    self.sensor = nil
    self.values = {}
    self.last.clear()
    self.fresh = false
    self.state = nil
  end

  # Frames

  def frame_size(buf, at)
    if buf[at] != 0xF4 && buf[at] != 0xFD return 0 end
    if at + 8 > buf.size() return 8 end
    var head = buf.get(at, 2)
    var next = buf.get(at + 2, 2)
    if (head != 0xF3F4 || next != 0xF1F2) && (head != 0xFCFD || next != 0xFAFB) return 0 end
    var length = buf.get(at + 4, 2)
    # The documents of LD2412 and LD2451 show a length of 11 in front of these 12 bytes.
    if length == 11 && head == 0xFCFD && buf[at + 6] == 0xA0 length = 12 end
    return length <= 64 ? 10 + length : 0
  end

  def frame(buf, at, count)
    var tail = buf.get(at + count - 4, 2)
    var end_ = buf.get(at + count - 2, 2)
    if buf[at] == 0xFD
      if tail != 0x0304 || end_ != 0x0102 return false end
      self.answer(buf, at, count)
      return true
    end
    if tail != 0xF7F8 || end_ != 0xF5F6 return false end
    var state
    if self.model == nil
      return true
    elif self.model == 0x2451          # 10 bytes without a target
      state = count > 10 ? buf[at + 6] : 0
      if count != (state > 0 ? 12 + 5 * state : 10) return false end
    elif self.model == 0x2420
      if count != 45 return false end
      state = buf[at + 6]
    else
      if count < 19 || buf[at + 7] != 0xAA return false end
      var m = self.MODELS[self.model]
      if buf[at + 6] == 1 && count < m[3] + m[1] + 4 return false end
      state = buf[at + 8]
    end
    self.last.resize(count)
    self.last.setbytes(0, buf, at, count)
    self.fresh = true
    if state != self.state
      self.state = state
      var on_state = self.on_state
      if on_state != nil on_state(state) end
    end
    return true
  end

  def every_second()
    if self.fresh
      self.fresh = false
      if self.sensor == nil
        import sensor
        self.sensor = sensor.add(self.name != nil ? self.name : self.MODELS[self.model][0],
                                 self.fields(sensor))
      end
      self.update()
      self.publish()
      return
    end
    self.missed += 1
    if self.missed <= self.TIMEOUT return end
    self.missed = 0
    self.state = nil
    self.last.clear()
    if self.sensor != nil self.clear() end
    if self.queue.size() == 0 && self.wait == 0 self.detect() end
  end

  # Values of the last report.
  def update()
    var report = self.last
    var values = self.values
    var state = self.state
    if self.model == 0x2420
      values["Presence"] = state
      values["Distance"] = report.get(7, 2) / 100.0
    elif self.model == 0x2451
      var at
      for i : 0 .. state - 1
        var next = 8 + 5 * i
        if at == nil || report[next + 1] < report[at + 1] at = next end
      end
      values["Targets"] = state
      values["Angle"] = at != nil ? report[at] - 128 : nil
      values["Distance"] = at != nil ? report[at + 1] : nil
      values["Direction"] = at != nil ? report[at + 2] : nil
      values["Speed"] = at != nil ? report[at + 3] : nil
      values["SNR"] = at != nil ? report[at + 4] : nil
    else
      var moving = (state & 1) != 0
      var still = (state & 2) != 0
      values["MovingDistance"] = moving ? report.get(9, 2) / 100.0 : 0
      values["MovingEnergy"] = moving ? report[11] : 0
      values["StaticDistance"] = still ? report.get(12, 2) / 100.0 : 0
      values["StaticEnergy"] = still ? report[14] : 0
      if self.model == 0x0100
        values["Distance"] = state != 0 ? report.get(15, 2) / 100.0 : 0
      elif self.model == 0x2412
        values["Light"] = report[6] == 1 ? report[45] : nil
      end
    end
  end

  # Console

  def list(buf, at, count, width)
    var values = []
    for i : 0 .. count - 1
      values.push(buf.get(at + i * width, width))
    end
    return values
  end

  def show_report()
    import json
    var report = self.last
    if report.size() == 0
      newmota.resp_cmnd_failed()       # no report yet
      return
    end
    var m = self.MODELS[self.model]
    var answer
    if self.model == 0x2451
      answer = []
      for i : 0 .. self.state - 1
        var at = 8 + 5 * i
        answer.push({"angle": report[at] - 128, "distance": report[at + 1],
                     "direction": report[at + 2] == 1 ? "approach" : "away",
                     "speed": report[at + 3], "snr": report[at + 4]})
      end
    elif self.model == 0x2420
      answer = {"presence": self.state, "range": report.get(7, 2),
                "gates": self.list(report, m[2], m[1], 2)}
    else
      answer = {"distance": [report.get(9, 2), report.get(12, 2)], "energy": [report[11], report[14]]}
      if report[6] == 1
        answer["moving_energies"] = self.list(report, m[2], m[1], 1)
        answer["static_energies"] = self.list(report, m[3], m[1], 1)
        if m[4] > 0 answer["light"] = report[m[4]] end
      end
    end
    newmota.resp_cmnd(json.dump({m[0]: answer}))
  end

  def show_parameters()
    import json
    var p = self.parameters
    if p == nil
      newmota.resp_cmnd_failed()       # the radar has not told them
      return
    end
    newmota.resp_cmnd(json.dump({self.MODELS[self.model][0]: {"Duration": p.get(20, 2),
      "Moving": {"Gates": p[0], "Sensitivity": self.list(p, 2, 9, 1)},
      "Static": {"Gates": p[1], "Sensitivity": self.list(p, 11, 9, 1)}}}))
  end

  # A command with three numbered values.
  def setting(command, a, b, c)
    var data = bytes()
    data.add(command, 1)
    data.add(0, 2) data.add(a, 4)
    data.add(1, 2) data.add(b, 4)
    data.add(2, 2) data.add(c, 4)
    return data
  end

  def set_duration(payload)
    var seconds = int(payload)
    if self.model == nil
      newmota.resp_cmnd_failed()
    elif payload == "0"
      self.configure([bytes("A2"), bytes("A3")])       # factory reset, restart
      newmota.resp_cmnd_done()
    elif seconds > 0 && seconds <= 65535
      self.configure([self.setting(0x60, 8, 8, seconds), bytes("61")])
      newmota.resp_cmnd('{"Duration":' + str(seconds) + '}')
    else
      self.show_parameters()
    end
  end

  # at: place of the first gate in the parameters. The radar takes both sensitivities of a gate
  # together, so nothing is sent before it has told them.
  def set_sensitivity(at, payload)
    import string
    var p = self.parameters
    if p != nil && payload != ""
      var commands = []
      for text : string.split(payload, ",")
        var gate = commands.size()
        var value = int(text)
        if gate > 8 break end
        if value >= 0 && value <= 100 p[at + gate] = value end
        commands.push(self.setting(0x64, gate, p[2 + gate], p[11 + gate]))
      end
      commands.push(bytes("61"))
      self.configure(commands)
    end
    self.show_parameters()
  end

  def set_engineering(payload)
    if self.model == nil
      newmota.resp_cmnd_failed()
      return
    end
    var on = int(payload) > 0
    self.configure([on ? bytes("620100") : bytes("63")])
    newmota.resp_cmnd('{"EngineeringMode":' + str(on) + '}')
  end

  def set_resolution(payload)
    if self.model == nil || payload == ""
      newmota.resp_cmnd_failed()
      return
    end
    var data = bytes("AA")
    data.add(int(payload), 2)
    self.configure([data])
    newmota.resp_cmnd('{"DistanceResolution":' + str(int(payload)) + '}')
  end

  # Berry calls this again when it frees the instance; the commands may be another one's by then.
  def deinit()
    import global
    if global.ld24xx == self
      for command : ["Duration", "MovingSens", "StaticSens", "EngMode", "DistRes", "Get"]
        newmota.remove_cmd("LD2" + command)
      end
      global.ld24xx = nil
    end
    super(self).deinit()
  end
end
