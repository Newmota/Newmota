# Solidified as the class of the one instance the firmware keeps, rooted natively out of reach
# of scripts. Shaped like Tasmota's add_extension and unload_extension
# (lib/libesp32/berry_tasmota/src/embedded/tasmota_class.be 859-882, 950-970).
# SPDX-License-Identifier: GPL-3.0-or-later

#@ solidify:Extensions

class Extensions
  static dir = "/ext/"
  var _ext    # id -> running instance
  var _cls    # id -> the manifest's class global that start() read

  def init()
    self._ext = {}
    self._cls = {}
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
    self._cls[id] = cls
  end

  # Reports whether the extension runs; the boot load skips one that ExtStart started first.
  def running(id)
    return self._ext.contains(id)
  end

  # Forgets the instance and removes the driver first, so the stop completes whatever unload()
  # does; then calls unload() if the instance has one, undefines the manifest's class global
  # while it still names this class, and collects garbage. What unload() leaves stays until
  # restart.
  def stop(id)
    import global
    import introspect
    var inst = self._ext.find(id)
    if inst == nil
      raise "value_error", "not running"
    end
    var name = self._cls.find(id)
    self._ext.remove(id)
    self._cls.remove(id)
    newmota.remove_driver(inst)
    if introspect.contains(inst, "unload")
      try
        inst.unload()
      except .. as error, message
        log("EXT: " + id + ": unload failed [" + str(error) + "] " + str(message), 1)
      end
    end
    if global.contains(name) && global.(name) == classof(inst)
      global.undef(name)
    end
    inst = nil
    newmota.gc()
  end

  # Returns the JSON object of the Ext command: the running IDs, the stopped ones in <dir> and
  # the disabled ones (trailing _). A running extension whose file was disabled is in both
  # Running and Disabled.
  def list()
    import json
    import path
    import string
    var running = [], stopped = [], disabled = []
    for name : path.listdir(self.dir[0..-2])
      var off = string.endswith(name, "_")
      var base = off ? name[0..-2] : name
      var id
      if string.endswith(base, ".be")
        id = base[0..-4]
      elif string.endswith(base, ".next")
        id = base[0..-6]
      end
      if id == nil || size(id) == 0 || path.isdir(self.dir + name)
        continue
      end
      var target = off ? disabled : (self._ext.contains(id) ? running : stopped)
      if target.find(id) == nil
        target.push(id)
      end
    end
    for id : self._ext.keys()
      if running.find(id) == nil
        running.push(id)
      end
    end
    return '{"Running":' + json.dump(running) + ',"Stopped":' + json.dump(stopped) +
           ',"Disabled":' + json.dump(disabled) + '}'
  end
end
