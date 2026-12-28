# Window coverings: the configured shutters, and the cluster that bridged ones use too.
# Adapted from Tasmota lib/libesp32/berry_matter/src/embedded/Matter_Plugin_2_Shutter.be and
# Matter_Plugin_3_ShutterTilt.be, Copyright (C) 2023  Stephan Hadinger & Theo Arends
# SPDX-License-Identifier: GPL-3.0-or-later

#@ solidify:Matter_LocalShutter,weak
#@ solidify:Matter_WindowCovering,weak

# A shutter with Matter's interface: ready(), get() and send(). get() gives a list of position,
# target, direction, tilt, tilt target, tilt minimum, tilt maximum and inverted, or nil.
class Matter_LocalShutter
  var index

  def init(index)
    self.index = index
  end

  def ready()
    return self.get() != nil
  end

  def get()
    return matter.shutter(self.index)
  end

  def send(command, value)
    import newmota
    newmota.cmd("Shutter" + command + str(self.index + 1) + (value != nil ? " " + str(value) : ""))
  end
end

# Lift, and tilt when the shutter turns slats. Matter counts closed, Tasmota open percent.
class Matter_WindowCovering : Matter_Cluster
  static var CLUSTER = 0x0102
  static var REVISION = 5
  static var FULL = 10000
  static var ACTIONS = ["StopOpen", "StopClose", "Stop"]

  var shutter, last

  def init(endpoint, shutter)
    super(self).init(endpoint)
    self.shutter = shutter
    self.last = shutter.get()
  end

  # Adds the endpoints of all configured shutters
  static def add_to(device)
    var index = 0
    while matter.shutter(index) != nil
      index += 1
      _class.add(device, matter.LocalShutter(index - 1), "shutter" + str(index))
    end
  end

  static def add(device, shutter, name)
    var e = device.add_endpoint(0x0202, 3, name)
    e.clusters.push(matter.Groups(e))
    e.clusters.push(_class(e, shutter))
    return e
  end

  # The POWER indices that shutters use
  static def relays()
    var used = []
    var index = 0
    var s = matter.shutter(index)
    while s != nil
      used.push(s[8])
      used.push(s[8] + 1)
      index += 1
      s = matter.shutter(index)
    end
    return used
  end

  def has_tilt()
    return self.last != nil && self.last[5] < self.last[6]
  end

  # Lift and tilt, both position aware
  def features()
    return self.has_tilt() ? 0x17 : 0x05
  end

  def all_attributes()
    return [0, 5, 7, 0x0A, 0x0B, 0x0D, 0x0E, 0x17] + (self.has_tilt() ? [0x0C, 0x0F] : []) + self.GLOBALS
  end

  def accepted()
    return self.has_tilt() ? [0, 1, 2, 5, 8] : [0, 1, 2, 5]
  end

  def read_global(device, session, attr, w, t)
    if attr == 0xFFF9
      self.int_list(w, t, self.accepted())
      return true
    end
    return super(self).read_global(device, session, attr, w, t)
  end

  static def lift(s, percent)
    return (s[7] != 0 ? percent : 100 - percent) * 100
  end

  def slats(s, angle)
    var part = (angle - s[5]) * self.FULL / (s[6] - s[5])
    return part < 0 ? 0 : (part > self.FULL ? self.FULL : part)
  end

  def read(device, session, attr, w, t)
    var s = self.last
    var value
    if attr == 0 || attr == 0x0D    value = 0xFF       # An unknown kind of covering
    elif attr == 5 || attr == 0x17  value = 0
    elif attr == 7                  value = self.has_tilt() ? 0x19 : 0x09
    elif attr == 0x0A || attr == 0x0B || attr == 0x0E
      if s != nil
        if attr == 0x0A             value = s[2] == 0 ? 0 : (s[2] > 0 ? 1 : 2)
        else                        value = self.lift(s, s[attr == 0x0B ? 1 : 0])
        end
      end
    elif (attr == 0x0C || attr == 0x0F) && self.has_tilt()
      value = self.slats(s, s[attr == 0x0C ? 4 : 3])
    else
      return false
    end
    if value != nil   w.uint(t, value)    else w.null(t)    end
    return true
  end

  # As in Tasmota, UpOrOpen and DownOrClose stop a shutter that moves
  def invoke(device, session, command, fields, exchange)
    if self.accepted().find(command) == nil    return 0x81   end
    if !self.shutter.ready()    return 0x01   end
    if command <= 2
      self.shutter.send(self.ACTIONS[command], nil)
    else
      var part = isinstance(fields, map) ? fields.find(0) : nil
      if type(part) != 'int'    return 0x85   end
      if part < 0 || part > self.FULL   return 0x87   end
      var s = self.last
      if command == 8
        self.shutter.send("Tilt", s[5] + (part * (s[6] - s[5]) + self.FULL / 2) / self.FULL)
      else
        part = part / 100
        self.shutter.send("Position", s != nil && s[7] != 0 ? part : 100 - part)
      end
    end
    self.follow(device)
    return 0
  end

  def poll(device)
    self.follow(device)
  end

  def follow(device)
    var now = self.shutter.get()
    var before = self.last
    if now == nil   return    end
    self.last = now
    var attributes = [0x0E, 0x0B, 0x0A, 0x0F, 0x0C]
    for i : 0 .. 4
      if before == nil || now[i] != before[i]
        device.changed(self.endpoint.id, self.CLUSTER, attributes[i])
      end
    end
  end
end
