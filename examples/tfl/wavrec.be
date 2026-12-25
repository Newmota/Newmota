# Records the microphone to a WAV file with the command WavRec<seconds> <file>, after Tasmota's
# wavrec.be. The samples are the ones TFL's "MIC" session hears, with the gain of I2SConfig, so
# these files are the best training data for tools/tfl_train. Needs USE_BERRY_AUDIO.
# Set the microphone up first. SlotMask 1 records only the left channel, as TFL hears it and
# tools/tfl_train needs it; a gain of 16 to 32 is usual:
#   I2SConfig {"Rx":{"SampleRate":16000,"SlotMask":1,"Gain":30}}
# Upload it, then in autoexec.be: load("wavrec.be")
#
# WavRec5 /anna_on.wav   records 5 seconds. Say the word about once per second.

import audio

class WavRec
  var session, file, name, left, size

  def init(seconds, name)
    self.name = name
    self.file = open(name, "w")
    # The endpoint "berry" keeps the samples for read(). Rate, width and pins are I2SConfig's.
    self.session = audio.Session({"source": "microphone", "sink": "custom", "codec": "none",
      "location": "berry"})
    self.session.start()
    var mic = self.session.status()
    var frame = mic["channels"] * mic["bits"] / 8
    self.size = seconds * mic["rate"] * frame
    self.left = self.size
    self.file.write(self.header(mic["rate"], mic["channels"], mic["bits"], self.size))
    newmota.add_driver(self)
    log(f"WAV: {seconds} s to {name}, {mic['rate']} Hz, {mic['bits']} bit")
  end

  def header(rate, channels, bits, length)
    var frame = channels * bits / 8
    var h = bytes().fromstring("RIFF")
    h.add(length + 36, 4)         # bytes after this field
    h += bytes().fromstring("WAVEfmt ")
    h.add(16, 4)                  # bytes of the format, up to "data"
    h.add(1, 2)                   # PCM
    h.add(channels, 2)
    h.add(rate, 4)
    h.add(rate * frame, 4)        # bytes per second
    h.add(frame, 2)               # bytes per sample of all channels
    h.add(bits, 2)
    h += bytes().fromstring("data")
    h.add(length, 4)
    return h
  end

  def every_50ms()
    try
      var samples = self.session.read()
      if samples != nil
        if size(samples) > self.left samples.resize(self.left) end
        self.file.write(samples)
        self.left -= size(samples)
        if self.left == 0 self.finish("done") end
      elif self.session.status()["state"] != 1
        self.finish(self.session.status()["result"])
      end
    except .. as e, message
      self.finish(message)        # such as a full filesystem
    end
  end

  # Also stops a recording early; the header then gets the real length.
  def finish(reason)
    newmota.remove_driver(self)
    self.session.close()
    if self.left > 0
      self.size -= self.left
      self.file.seek(4)
      self.file.write(bytes().add(self.size + 36, 4))
      self.file.seek(40)
      self.file.write(bytes().add(self.size, 4))
    end
    self.file.close()
    log(f"WAV: {self.name} {reason}, {self.size} bytes of sound")
  end
end

newmota.add_cmd("WavRec", def (cmd, seconds, name)
  try
    WavRec(seconds, name)
    newmota.resp_cmnd_done()
  except .. as e, message
    log(f"WAV: {message}", 2)
    newmota.resp_cmnd_error()
  end
end)
