# Voice control: recognizes several words with TensorFlow Lite and runs a command for each, after
# the speech example of the Tasmota docs. Works on an ESP32 without PSRAM.
# Needs USE_BERRY_TF_LITE, USE_I2S and a microphone set up for 16 kHz and 16 bits:
#   I2SConfig {"Rx":{"SampleRate":16000,"SlotMask":1,"Gain":30}}
# tools/tfl_train makes commands.tflite and commands.be from recordings, with:
#   uv run tools/tfl_train/train.py <recordings> <output> --name commands
# Upload both and this file, then in autoexec.be: load("words.be")

import TFL
import commands                   # words, descriptor and model name of the training

class VoiceControl
  # What a word does. Words that are not listed are recognized and only logged.
  static var ACTIONS = {
    "up": "Power1 ON",
    "down": "Power1 OFF",
    "right": "Dimmer +",
    "left": "Dimmer -"
  }
  static var AVERAGES = 4         # results per decision: more is safer, but slower
  static var THRESHOLD = 200      # of 255, averaged: higher means fewer false alarms, more misses
  static var PAUSE = 20           # ticks of 50 ms without a decision after a word
  static var ARENA = 16000        # bytes of working memory, see TFL.stats()

  var output                      # one signed byte for each word
  var history, position           # the last results and the place of the next one
  var sums                        # of each word over the history
  var pause

  def init()
    var count = size(commands.words)
    self.output = bytes(-count)
    self.history = bytes(-count * self.AVERAGES)
    self.position = 0
    self.sums = []
    for i: 1 .. count self.sums.push(0) end
    self.pause = 0
    if TFL.begin("MIC", commands.descriptor) &&
       TFL.load(open(commands.model).readbytes(), self.output, self.ARENA)
      newmota.add_driver(self)
    end
    self.report()
  end

  # Adds the newest result to the sums and takes out the oldest one.
  def listen()
    for i: 0 .. size(self.sums) - 1
      var score = self.output.geti(i, 1) + 128
      self.sums[i] += score - self.history[self.position]
      self.history[self.position] = score
      self.position += 1
    end
    if self.position == size(self.history) self.position = 0 end
  end

  # The number of the word that was heard, or nil.
  def decide()
    if self.pause > 0 return nil end
    for i: 0 .. size(self.sums) - 1
      if self.sums[i] >= self.THRESHOLD * self.AVERAGES && commands.ignored.find(i) == nil
        self.pause = self.PAUSE
        return i
      end
    end
    return nil
  end

  def every_50ms()
    if self.pause > 0 self.pause -= 1 end
    if TFL.output(self.output)
      self.listen()
      var index = self.decide()
      if index != nil
        var word = commands.words[index]
        log(f"VOICE: {word}, {self.sums[index] / self.AVERAGES} of 255")
        var action = self.ACTIONS.find(word)
        if action != nil newmota.cmd(action) end
      end
    end
    self.report()
  end

  def report()
    var message = TFL.log()
    if message log("TFL: " + message) end
  end

  def stop()
    newmota.remove_driver(self)
    TFL.begin("")
  end
end

voice = VoiceControl()
