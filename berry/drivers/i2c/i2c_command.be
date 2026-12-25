# I2C_Command: base class for I2C chips that are controlled by Tasmota's commands, on I2C_Driver.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be first.
#
# class MyChip : I2C_Command
#   static var NAME = "MYCHIP", COMMANDS = ["MyLevel"]
#   def start() ... end                 # true when the chip is the expected one and is set up
#   def command(name, payload) ... end  # answers with newmota.resp_cmnd...
# end
#
# Several chips of a class are numbered in the order of creation: MyLevel1 is the first, MyLevel2
# the second. The number of a chip that is gone goes to the next new one; the others keep theirs.
#
# A chip of Tasmota's Driver<x> commands sets DRIVER = x instead of COMMANDS, and has
#   def execute(verb, words)    # members of the JSON answer, nil for a wrong command, or false
#   def state()                 # the same for STATUS
# Words are upper case; words[0] is the verb with its digit, which selects the chip from 0.

#@ solidify:I2C_Command
#@ requires:USE_I2C

class I2C_Command : I2C_Driver
  static var NAME = "", COMMANDS = [], DRIVER = 0

  var number        # of the chip among those of its class, from 0
  var chips         # list of them, nil for one that is gone

  def init(addr)
    super(self).init(/ chip -> chip.start() ? chip.NAME : nil, addr)
    if self.wire != nil self.add_commands() end
  end

  # global.i2c_commands has the list of chips for each NAME.
  def add_commands()
    import global
    if global.i2c_commands == nil global.i2c_commands = {} end
    if !global.i2c_commands.contains(self.NAME) global.i2c_commands[self.NAME] = [] end
    self.chips = global.i2c_commands[self.NAME]
    self.number = self.chips.find(nil)
    if self.number == nil
      self.number = size(self.chips)
      self.chips.push(nil)
    end
    self.chips[self.number] = self
    for name : self.COMMANDS self.add_command(name, self.NAME) end
    if self.DRIVER
      newmota.add_cmd("Driver", def (cmd, idx, payload)
        for list : global.i2c_commands
          for chip : list
            if chip != nil && chip.DRIVER == idx return chip.drive(list, payload) end
          end
        end
        newmota.resp_cmnd_error()
      end)
    end
  end

  static def add_command(name, kind)
    import global
    newmota.add_cmd(name, def (cmd, idx, payload)
      var chips = global.i2c_commands[kind]
      var chip = idx >= 1 && idx <= size(chips) ? chips[idx - 1] : nil
      if chip != nil chip.command(name, payload) else newmota.resp_cmnd_error() end
    end)
  end

  # Name in the answers to Driver<x>, as Tasmota numbers it.
  def label()
    return self.number > 0 ? f"{self.NAME}-{self.number + 1}" : self.NAME
  end

  # Driver<x> <verb>[<chip>] <values>, separated by spaces, commas or equal signs.
  static def drive(chips, payload)
    import string
    var words = []
    for word : string.split(string.tr(string.toupper(payload), "=,", "  "), " ")
      if word != "" words.push(word) end
    end
    if size(words) == 0 return newmota.resp_cmnd_error() end
    var verb = words[0]
    var index
    if verb[-1] >= "0" && verb[-1] <= "9"
      index = int(verb[-1])
      verb = verb[0 .. -2]
    end
    if index != nil || verb != "STATUS"             # one chip; STATUS alone is for all
      if index == nil index = 0 end
      if index >= size(chips) || chips[index] == nil return newmota.resp_cmnd_error() end
      chips = [chips[index]]
    end
    var text = ""
    for chip : chips
      if chip == nil continue end
      var members = verb == "STATUS" ? chip.state() : chip.execute(verb, words)
      if members == nil return newmota.resp_cmnd_error() end
      if members == false return newmota.resp_cmnd_failed() end
      text += (text != "" ? "," : "") + f'"{chip.label()}":' + "{" + members + "}"
    end
    newmota.resp_cmnd("{" + text + "}")
  end

  # Berry calls deinit() again when it frees the instance, also after a constructor that failed.
  # When Berry ends, self may be the part of this class alone, without the statics of the driver's
  # class.
  def deinit()
    import global
    if self.wire == nil || self.chips == nil return end
    self.wire = nil
    var driver = self.chips[self.number]
    self.chips[self.number] = nil
    for chip : self.chips
      if chip != nil return end
    end
    global.i2c_commands.remove(driver.NAME)
    for name : driver.COMMANDS newmota.remove_cmd(name) end
    if !driver.DRIVER return end
    for list : global.i2c_commands
      for chip : list
        if chip != nil && chip.DRIVER return end
      end
    end
    newmota.remove_cmd("Driver")
  end
end
