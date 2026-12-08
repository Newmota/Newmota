# Solidified as the class of the one instance the firmware keeps, rooted natively out of reach
# of scripts. Shaped like Tasmota's add_extension
# (lib/libesp32/berry_tasmota/src/embedded/tasmota_class.be 859-882).
# SPDX-License-Identifier: GPL-3.0-or-later

#@ solidify:Extensions

class Extensions
  static dir = "/ext/"
  var _ext    # id -> running instance

  def init()
    self._ext = {}
  end

  # Reads the map of <dir><id>.json ({} when the file is missing), runs the main file, creates
  # `cls` with the map and registers the instance as a driver. The firmware has checked the
  # manifest and calls this in a protected call of its own; a raise leaves the extension stopped.
  def start(id, main, cls)
    import global
    import json
    import path
    if self._ext.contains(id)
      raise "value_error", "already started"
    end
    var settings = {}
    var name = self.dir + id + ".json"
    if path.exists(name)
      var f = open(name)
      var text = f.read()
      f.close()
      settings = json.load(text)
      if !isinstance(settings, map)
        raise "value_error", name + " is not a JSON object"
      end
    end
    compile(main, "file")()
    var c = global.(cls)
    if type(c) != "class"
      raise "value_error", "class " + cls + " not found"
    end
    var inst = c(settings)
    newmota.add_driver(inst)
    self._ext[id] = inst
  end
end
