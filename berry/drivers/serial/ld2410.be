# Hi-Link LD2410 presence radar on a UART.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The radar's TX goes to rx, its RX to tx. Supply 5 V, signals 3.3 V. Not tested on hardware.
#
# Needs serial_driver.be and serial_sensor.be first.
# app.be:       var radar = Ld2410(RX_PIN, TX_PIN)
#               newmota.add_driver(radar)
#               radar.on_state = def (state) print("presence", state) end      # optional
#
# on_state gets each change at once: 0 nobody, 1 moving, 2 still, 3 both.
#
# SENSOR: "LD2410" with Distance (detected), MovingDistance and StaticDistance in m, MovingEnergy
# and StaticEnergy from 0 to 100. Tasmota has two lists there, which the sensor module cannot hold.
#
# Tasmota's commands; the first three write the radar's flash:
#   LD2410Duration 5             seconds until nobody is reported; 0 is a factory reset
#   LD2410MovingSens 50,50,40    sensitivity from 0 to 100, from gate 0 on, 0.75 m each
#   LD2410StaticSens 0,0,40
#   LD2410EngineeringStart / LD2410EngineeringEnd / LD2410Get     energy of every gate
#
# Frames and commands follow Hi-Link's "LD2410 serial communication protocol V1.02". Light and pin
# in LD2410Get are known only from Tasmota's driver.

#@ solidify:Ld2410
#@ requires:USE_SERIAL,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ld2410 : Serial_Sensor
  static var NAME = "LD2410"
  static var BAUD = 256000

  var on_state      # function that gets the new state, or nil
  var state         # nil until the first frame
  var fresh         # true when a frame came since the last second
  var parameters    # gates, sensitivities and duration, as the radar sends them; nil until read
  var gates         # energy of every gate, only in engineering mode
  var queue         # commands still to send; the first one waits for its answer
  var tries         # how often the first command was sent
  var wait          # ticks until its answer is overdue, or until a restart is over

  def init(rx, tx, name)
    self.queue = []
    self.tries = 0
    self.wait = 0
    super(self).init(rx, tx, name)
    newmota.add_cmd("LD2410Duration", / cmd, idx, payload -> self.set_duration(payload))
    newmota.add_cmd("LD2410MovingSens", / cmd, idx, payload -> self.set_sensitivity(2, payload))
    newmota.add_cmd("LD2410StaticSens", / cmd, idx, payload -> self.set_sensitivity(11, payload))
    newmota.add_cmd("LD2410Get", / -> self.show_gates())
    newmota.add_cmd("LD2410EngineeringStart", / -> self.set_engineering(0x62))
    newmota.add_cmd("LD2410EngineeringEnd", / -> self.set_engineering(0x63))
    self.configure([bytes("61")])
  end

  def fields(sensor)
    return {"Distance": sensor.DISTANCE, "MovingDistance": sensor.DISTANCE,
            "StaticDistance": sensor.DISTANCE, "MovingEnergy": sensor.COUNT,
            "StaticEnergy": sensor.COUNT}
  end

  # Sends commands, each once the one before is answered. The radar takes them only between FF and
  # FE, and reports nothing meanwhile. A command is its low byte and its values.
  def configure(commands)
    var idle = self.queue.size() == 0
    self.queue.push(bytes("FF0100"))
    for command : commands
      self.queue.push(command)
    end
    self.queue.push(bytes("FE"))
    if idle && self.wait == 0 self.send() end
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
    if payload == "0"
      self.configure([bytes("A2"), bytes("A3")])       # factory reset, restart
      newmota.resp_cmnd_done()
      return
    end
    var p = self.parameters
    var seconds = int(payload)
    if p != nil && seconds > 0 && seconds <= 65535
      p.set(20, seconds, 2)
      self.configure([self.setting(0x60, p[0], p[1], seconds), bytes("61")])
    end
    self.show_parameters()
  end

  # at: place of the first gate in the parameters.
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

  def set_engineering(command)
    self.gates = nil
    self.configure([bytes().add(command, 1)])
    newmota.resp_cmnd_done()
  end

  def list(buf, at, count)
    var values = []
    for i : at .. at + count - 1
      values.push(buf[i])
    end
    return values
  end

  def show_parameters()
    import json
    var p = self.parameters
    if p == nil
      newmota.resp_cmnd_failed()       # the radar has not answered yet
      return
    end
    newmota.resp_cmnd(json.dump({"LD2410": {"Duration": p.get(20, 2),
      "Moving": {"Gates": p[0], "Sensitivity": self.list(p, 2, 9)},
      "Static": {"Gates": p[1], "Sensitivity": self.list(p, 11, 9)}}}))
  end

  def show_gates()
    import json
    var g = self.gates
    if g == nil
      newmota.resp_cmnd_failed()       # not in engineering mode
      return
    end
    newmota.resp_cmnd(json.dump({"LD2410": {"Moving energy": self.list(g, 0, 9),
      "Static energy": self.list(g, 9, 9), "Light": g[18], "Out_pin": g[19]}}))
  end

  def every_100ms()
    self.poll()
    if self.wait == 0 return end
    self.wait -= 1
    if self.wait > 0 return end
    if self.queue.size() == 0
      self.configure([bytes("61")])    # restarted
    elif self.tries == 0 || (self.queue[0][0] == 0xFF && self.tries < 4)
      self.send()
    else
      log("LD2: no answer to command " + self.queue[0][0 .. 0].tohex(), 2)
      self.queue.clear()
      self.tries = 0
    end
  end

  def every_second()
    if self.fresh
      self.fresh = false
      self.publish()
    end
    super(self).every_second()
  end

  def frame_size(buf, at)
    if buf[at] != 0xF4 && buf[at] != 0xFD return 0 end
    if at + 6 > buf.size() return 6 end
    var head = buf.get(at, 2)
    var next = buf.get(at + 2, 2)
    if (head != 0xF3F4 || next != 0xF1F2) && (head != 0xFCFD || next != 0xFAFB) return 0 end
    var length = buf.get(at + 4, 2)
    return length <= 64 ? 10 + length : 0
  end

  def frame(buf, at, count)
    var tail = buf.get(at + count - 4, 2)
    var last = buf.get(at + count - 2, 2)
    if buf[at] == 0xFD
      if tail != 0x0304 || last != 0x0102 return false end
      self.answer(buf, at, count)
      return true
    end
    if tail != 0xF7F8 || last != 0xF5F6 || count < 23 || buf[at + 7] != 0xAA ||
       buf[at + count - 6] != 0x55 return false end
    self.fresh = true
    var state = buf[at + 8]
    self.values["MovingDistance"] = state ? buf.get(at + 9, 2) / 100.0 : 0
    self.values["MovingEnergy"] = state ? buf[at + 11] : 0
    self.values["StaticDistance"] = state ? buf.get(at + 12, 2) / 100.0 : 0
    self.values["StaticEnergy"] = state ? buf[at + 14] : 0
    self.values["Distance"] = state ? buf.get(at + 15, 2) / 100.0 : 0
    if buf[at + 6] == 1 && count >= 45 self.gates = buf[at + 19 .. at + 38] end
    if state != self.state
      self.state = state
      var on_state = self.on_state
      if on_state != nil on_state(state) end
    end
    return true
  end

  # The answer repeats the command with a second byte of 1, then has a status, 0 for success.
  def answer(buf, at, count)
    if self.tries == 0 || buf[at + 6] != self.queue[0][0] || buf[at + 7] != 1 return end
    var command = buf[at + 6]
    if buf.get(at + 8, 2) != 0
      log("LD2: command " + self.queue[0][0 .. 0].tohex() + " refused", 2)
    elif command == 0x61 && count >= 38
      self.parameters = buf[at + 12 .. at + 33]
    end
    self.queue.pop(0)
    self.tries = 0
    self.wait = 0
    if command == 0xA3
      self.queue.clear()
      self.parameters = nil
      self.wait = 20                   # until it runs again
    elif self.queue.size() > 0
      self.send()
    end
  end

  def deinit()
    for command : ["Duration", "MovingSens", "StaticSens", "Get", "EngineeringStart",
                   "EngineeringEnd"]
      newmota.remove_cmd("LD2410" + command)
    end
    super(self).deinit()
  end
end
