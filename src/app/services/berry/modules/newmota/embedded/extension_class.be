# Solidified as the class of the one instance the firmware keeps, rooted natively out of reach
# of scripts. Shaped like Tasmota's add_extension and unload_extension
# (lib/libesp32/berry_tasmota/src/embedded/tasmota_class.be 859-882, 950-970).
# SPDX-License-Identifier: GPL-3.0-or-later

#@ solidify:Extensions

class Extensions
  var _ext    # id -> running instance
  var _cls    # id -> the manifest's class global that start() read

  def init()
    self._ext = {}
    self._cls = {}
  end

  # Runs the main file, creates `cls` and registers the instance as a driver. The firmware has
  # checked the manifest and calls this in a protected call of its own; a raise leaves the
  # extension stopped.
  def start(id, main, cls)
    import global
    if self._ext.contains(id)
      raise "value_error", "already started"
    end
    compile(main, "file")()
    var c = global.(cls)
    if type(c) != "class"
      raise "value_error", "class " + cls + " not found"
    end
    var inst = c()
    newmota.add_driver(inst)
    self._ext[id] = inst
    self._cls[id] = cls
  end

  # Reports whether the extension runs; the boot load skips one that Ext start started first.
  def running(id)
    return self._ext.contains(id)
  end

  # Forgets the instance and removes the driver first, so the stop completes whatever unload()
  # does; then calls unload() if the instance has one, undefines the manifest's class global
  # while it still names this class, and collects garbage. What unload() leaves stays until
  # restart. Returns false when the extension does not run.
  def stop(id)
    import global
    import introspect
    var inst = self._ext.find(id)
    if inst == nil
      return false
    end
    log("EXT: stopping " + id, 2)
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
    return true
  end

  # Returns the JSON object of the Ext command: the running IDs, the stopped ones in / and
  # the disabled ones (trailing _). A running extension whose file was renamed by hand is in
  # both Running and Disabled.
  def list()
    import json
    import path
    import string
    var running = [], stopped = [], disabled = []
    for name : path.listdir("/")
      var off = string.endswith(name, "_")
      var base = off ? name[0..-2] : name
      if !string.endswith(base, ".next") || size(base) == 5 || path.isdir("/" + name)
        continue
      end
      var id = base[0..-6]
      var target = off ? disabled : (self._ext.contains(id) ? running : stopped)
      target.push(id)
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
