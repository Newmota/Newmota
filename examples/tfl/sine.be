# The "Hello World" of TensorFlow Lite: a tiny model that has learned the sine function draws it as
# a moving bar in the console. Needs USE_BERRY_TF_LITE.
# tools/tfl_train/sine.py makes the model. Upload sine.tflite and this file, then: load("sine.be")
# To end it: sine.stop()

import TFL

class Sine
  var input, output, angle

  def init()
    self.input = bytes(-4)        # one float, the size must match the model
    self.output = bytes(-4)       # the same
    self.angle = 0.0
    TFL.begin("BUF")              # a session that takes its input from Berry
    TFL.load(open("/sine.tflite").readbytes(), self.output, 3000)
    TFL.input(self.input)
    newmota.add_driver(self)
  end

  def every_50ms()
    if TFL.output(self.output)    # true once for each result
      var bar = ""
      for i: 0 .. int((self.output.getfloat(0) + 1) * 15) bar += "=" end
      print(bar)
      self.angle += 0.1
      if self.angle > 6.28 self.angle = 0.0 end
      self.input.setfloat(0, self.angle)
      TFL.input(self.input)
    end
    var message = TFL.log()
    if message log("TFL: " + message) end
  end

  def stop()
    newmota.remove_driver(self)
    TFL.begin("")                 # ends the session and frees its memory
  end
end

sine = Sine()
