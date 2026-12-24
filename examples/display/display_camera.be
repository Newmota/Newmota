# Shows the camera on a color display with the img class, without LVGL.
# Needs USE_DISPLAY, USE_BERRY_IMAGE and USE_WEBCAM or USE_CSI_WEBCAM, and a running camera.
# Upload it, then run it from autoexec.be, after cam.register(), with: load("display_camera.be")
# To end it: newmota.remove_timer("display_camera")
#
# The panel shows the middle of the picture, pixel for pixel, so the smallest WcResolution shows
# the most. DisplayRotate turns the panel; WcMirror and WcFlip turn the picture.

import cam
import introspect

class DisplayCamera
  static PAUSE = 50  # milliseconds between two frames for the web interface, MQTT and other scripts
  var panel, frame

  def init()
    self.panel = display()
    self.frame = img()
    self.show()
  end

  def show()
    var ready = false
    try
      # RGB565 is big endian, the byte order of a two-channel pixmat.
      ready = cam.get_image(self.frame, img.RGB565)
    except "value_error" as e, m
      # A damaged frame is skipped; other errors end the script.
      if m != "img: invalid JPEG" raise e, m end
    end
    if ready
      # The buffer moves when a larger frame arrives, so its address is read for every frame.
      var info = self.frame.info()
      var width = info["width"]
      var height = info["height"]
      var pixels = bytes(introspect.toptr(info["buf_addr"]), info["size"])
      var picture = pixmat(pixels, width, height, 2)
      self.panel.blit(picture, (self.panel.width() - width) / 2, (self.panel.height() - height) / 2)
      self.panel.refresh()
    end
    newmota.set_timer(self.PAUSE, / -> self.show(), "display_camera")
  end
end

DisplayCamera()
