# Reads the four digits of a 7-segment clock with TensorFlow Lite, after the image example of the
# Tasmota docs. Needs USE_BERRY_TF_LITE, USE_BERRY_IMAGE and, for live pictures, a running camera.
#
# The model and the test picture are linked at https://tasmota.github.io/docs/TFL/: save them as
# /7d.lite and /dt.jpg. Upload this file, then: load("digits.be")
# The result goes to the console, and to MQTT as {"time":"12:34"} with every change.

import TFL

class Digits
  # One region per digit, as the ROI editor of the Tasmota docs prints them.
  static var REGIONS = [
    {"width": 32, "height": 32, "scaleX": 1, "shearY": 0, "transX": 189,
      "scaleY": 2.5161290322580645, "shearX": 0, "transY": 213},
    {"width": 32, "height": 32, "scaleX": 1.4193548387096775, "shearY": 0, "transX": 215,
      "scaleY": 2.5161290322580645, "shearX": 0, "transY": 210},
    {"width": 32, "height": 32, "scaleX": 1.4193548387096775, "shearY": 0, "transX": 269,
      "scaleY": 2.5161290322580645, "shearX": 0, "transY": 205},
    {"width": 32, "height": 32, "scaleX": 1.4193548387096775, "shearY": 0, "transX": 315,
      "scaleY": 2.5161290322580645, "shearX": 0, "transY": 200}
  ]
  static var LIVE = false         # true reads the camera, false the test picture
  static var THRESHOLD = 0        # of -128 to 127; below it a digit counts as not readable

  var picture, regions, output
  var digits, index               # the digits read so far and the number of the current one
  var waiting                     # for the model
  var last

  def init()
    self.regions = []
    for region: self.REGIONS self.regions.push(self.descriptor(region)) end
    self.picture = img()
    self.output = bytes(-10)      # one score for each of the digits 0 to 9
    self.digits = []
    self.index = 0
    self.waiting = false
    self.take_picture()
    TFL.begin("BUF")
    TFL.load(open("/7d.lite").readbytes(), self.output, 20000)
    newmota.add_driver(self)
  end

  def descriptor(m)
    var d = bytes(-24)
    d.setfloat(0, m["scaleX"])
    d.setfloat(4, m["shearX"])
    d.setfloat(8, m["shearY"])
    d.setfloat(12, m["scaleY"])
    d.seti(16, m["transX"], 2)
    d.seti(18, m["transY"], 2)
    d.seti(20, m["width"], 2)
    d.seti(22, m["height"], 2)
    return d
  end

  # True when there is a new picture.
  def take_picture()
    if self.LIVE
      import cam
      return cam.get_image(self.picture, img.GRAYSCALE)
    end
    self.picture.from_jpg(open("/dt.jpg").readbytes(), img.GRAYSCALE)
    return true
  end

  # The digit with the best score, or "-".
  def best()
    var digit = "-"
    var highest = self.THRESHOLD
    for i: 0 .. 9
      var score = self.output.geti(i, 1)
      if score > highest
        highest = score
        digit = str(i)
      end
    end
    return digit
  end

  def every_100ms()
    if !self.waiting
      # A new picture for every full reading, so the four digits belong together.
      if self.index == 0 && self.LIVE && !self.take_picture() return end
      # The model takes signed bytes; true shifts the grey values to them.
      self.waiting = TFL.input(self.picture.get_buffer(self.regions[self.index]), true)
    elif TFL.output(self.output)
      self.waiting = false
      self.digits.push(self.best())
      self.index += 1
      if self.index == size(self.regions) self.complete() end
    end
    var message = TFL.log()
    if message log("TFL: " + message) end
  end

  def complete()
    var d = self.digits
    var time = f"{d[0]}{d[1]}:{d[2]}{d[3]}"
    self.digits = []
    self.index = 0
    if time == self.last return end
    self.last = time
    log("DIGITS: " + time)
    import mqtt
    mqtt.publish("tele/clock", f'{{"time":"{time}"}}')
  end

  def stop()
    newmota.remove_driver(self)
    TFL.begin("")
  end
end

digits = Digits()
