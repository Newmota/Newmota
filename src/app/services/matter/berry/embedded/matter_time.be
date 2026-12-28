# Time Synchronization on the root node of a Matter camera, over the clock every other part of the
# firmware uses. NTP, GPS and the `Time` command outrank a controller's time; of the timezone
# settings and a controller's zone, the last one set decides. Only with USE_MATTER_CAMERA.
# Attributes and checks follow connectedhomeip's TimeSynchronizationCluster.cpp.

#@ solidify:Matter_TimeSync,weak

class Matter_TimeSync : Matter_Cluster
  static var CLUSTER = 0x0038
  static var REVISION = 2
  static var FEATURES = 0x0B          # TimeZone, NTPClient, TimeSyncClient
  static var ATTRIBUTES = [0, 1, 2, 3, 4, 5, 6, 7, 8, 0x0A, 0x0B, 0x0C]
  static var ACCEPTED = [0, 1, 2, 4, 5]
  static var GENERATED = [3]
  static var MAX_ZONES = 1
  static var MAX_DST = 4              # two years of transitions
  static var STORE = "time"
  # The clock's sources, as matter.time() numbers them
  static var MANUAL = 1, NTP = 2, RTC = 3, GPS = 4, CONTROLLER = 5
  static var RETRY = 60000, REFRESH = 3600000, FIRST_FAILURE = 300000

  var trusted                         # [fabric index, node id, endpoint] or nil
  var ntp                             # the controller's NTP server or nil
  var zone, name, dst                 # seconds, or nil while the device's own settings decide
  var own, active                     # the own offsets and the DST state last reported
  var source, granularity, from_node  # origin of the clock; the last two for CONTROLLER only
  var next_read, next_failure

  def init(endpoint)
    super(self).init(endpoint)
    self.dst = []
    self.granularity = 0
    self.next_read = matter.now()
    self.next_failure = self.next_read + self.FIRST_FAILURE
  end

  # Runs once the fabrics are known: a trusted time source belongs to one of them
  def load(device)
    var stored = matter.store_load(self.STORE)
    var v = stored != nil ? matter.tlv(stored) : nil
    if !isinstance(v, map)    return    end
    for f : device.fabrics
      if f.index == v.find(1)   self.trusted = [v[1], v[2], v[3]]   end
    end
    self.ntp = v.find(4)
    self.zone = v.find(5)
    self.name = v.find(6)
    self.dst = v.find(7, [])
    if self.ntp != nil    matter.ntp_server(self.ntp)   end
    if self.zone != nil   matter.zone_hold(nil, false)    end
  end

  def save()
    var w = matter.Tlv().st(nil)
    if self.trusted != nil
      w.uint(1, self.trusted[0])
      w.u64(2, self.trusted[1])
      w.uint(3, self.trusted[2])
    end
    if self.ntp != nil    w.str(4, self.ntp)    end
    if self.zone != nil   w.int(5, self.zone)   end
    if self.name != nil   w.str(6, self.name)   end
    self.write_dst(w, 7, self.dst)
    w.close()
    return matter.store_save(self.STORE, w.b) ? 0 : 1
  end

  static def write_dst(w, t, entries)
    w.arr(t)
    for e : entries
      w.st(nil)
      w.int(0, e[0])
      w.u64(1, matter.Fabric.id64(e[1]))
      if e[2] == nil    w.null(2)   else w.u64(2, matter.Fabric.id64(e[2]))    end
      w.close()
    end
    w.close()
  end

  # An epoch-us as text that sorts by time, since Berry has no 64-bit integer
  static def order(v)
    return matter.Fabric.id64(v).copy().reverse().tohex()
  end

  def invoke_privilege(command)
    return command == 2 || command == 4 ? 4 : 5
  end

  def event(device, id, w)
    device.add_event(self.endpoint.id, self.CLUSTER, id, 1, (w != nil ? w : matter.Tlv().st(7)).close().b)
  end

  def report(device, attributes)
    for attr : attributes   device.changed(self.endpoint.id, self.CLUSTER, attr)    end
  end

  # GranularityEnum. NTP here has whole seconds; how far an RTC drifted is unknown.
  def precision(source)
    if source == 0            return 0    end
    if source == self.RTC     return 1    end
    return source == self.CONTROLLER ? self.granularity : 2
  end

  # TimeSourceEnum
  def origin(source)
    if source == 0            return 0    end
    if source == self.NTP     return 4    end     # NonMatterSNTP
    if source == self.GPS     return 0x10   end   # GNSS
    if source == self.CONTROLLER    return self.from_node ? 3 : 2   end
    return 1                                      # Unknown
  end

  # The DST offset of the controller's table at a time, or nil when the table is empty
  def dst_at(utc)
    if size(self.dst) == 0    return nil    end
    var e = self.dst[0]
    return self.order(e[1]) <= self.order(utc) ? e[0] : 0
  end

  def read(device, session, attr, w, t)
    var now = matter.time()
    var utc = now[0]
    if attr == 0
      if utc == nil   w.null(t)   else w.u64(t, utc)    end
    elif attr == 1    w.uint(t, self.precision(now[1]))
    elif attr == 2    w.uint(t, self.origin(now[1]))
    elif attr == 3
      if self.trusted == nil    w.null(t)
      else
        w.st(t)
        w.uint(0, self.trusted[0])
        w.u64(1, self.trusted[1])
        w.uint(2, self.trusted[2])
        w.close()
      end
    elif attr == 4
      if self.ntp == nil    w.null(t)   else w.str(t, self.ntp)   end
    elif attr == 5
      w.arr(t)
      w.st(nil)
      w.int(0, self.zone != nil ? self.zone : matter.zone()[1])
      w.uint(1, 0)
      if self.name != nil   w.str(2, self.name)   end
      w.close()
      w.close()
    elif attr == 6
      var entries = self.dst
      if self.zone == nil             # the device's own rules, as they apply now
        var own = matter.zone()
        entries = [{0: own[2] - own[1], 1: 0, 2: nil}]
      end
      self.write_dst(w, t, entries)
    elif attr == 7
      var offset
      if self.zone == nil   offset = matter.zone()[2]
      elif utc != nil
        offset = self.dst_at(utc)
        if offset != nil    offset += self.zone   end
      end
      if utc == nil || offset == nil    w.null(t)   else w.u64(t, matter.time_shift(utc, offset))   end
    elif attr == 8      w.uint(t, 2)        # no time zone database
    elif attr == 0x0A   w.uint(t, self.MAX_ZONES)
    elif attr == 0x0B   w.uint(t, self.MAX_DST)
    elif attr == 0x0C   w.bool(t, true)
    else
      return false
    end
    return true
  end

  def invoke(device, session, command, fields, exchange)
    if !isinstance(fields, map)   return 0x85   end
    if command == 0       return self.set_utc(device, session, fields, exchange)
    elif command == 1     return self.set_trusted(device, session, fields)
    elif command == 2     return self.set_zone(device, fields.find(0))
    elif command == 4     return self.set_dst(device, fields.find(0))
    elif command == 5
      if !fields.contains(0)    return 0x85   end
      var server = fields[0]
      if server != nil
        if type(server) != 'string'   return 0x85   end
        if size(server) > 128   return 0x87   end
      end
      if !matter.ntp_server(server)   return 0x85   end
      self.ntp = server
      self.report(device, [4])
      return self.save()
    end
    return 0x81
  end

  def set_utc(device, session, fields, exchange)
    var granularity = fields.find(1)
    var source = fields.find(2, 0)
    if fields.find(0) == nil || type(granularity) != 'int' || granularity < 0 || granularity > 4 ||
       type(source) != 'int' || source < 0 || source > 0x10
      return 0x85
    end
    # The service refuses it itself while NTP, GPS or the Time command set the clock
    if granularity == 0 || granularity < self.precision(matter.time()[1]) ||
       !matter.time_set(matter.Fabric.id64(fields[0]))
      return device.cluster_failure(session, exchange, self.CLUSTER, 0, 2)    # TimeNotAccepted
    end
    self.accepted(device, granularity, false)
    return 0
  end

  def accepted(device, granularity, from_node)
    self.source = self.CONTROLLER
    self.granularity = granularity > 2 ? 2 : granularity
    self.from_node = from_node
    self.report(device, [1, 2])
  end

  def set_trusted(device, session, fields)
    # A commissioner sends this right after AddNOC, still over PASE
    var fabric = session.fabric != nil ? session.fabric : device.pending
    if fabric == nil    return 0x7E   end
    if !fields.contains(0)    return 0x85   end
    var v = fields[0]
    if v == nil
      self.trusted = nil
      self.event(device, 4)             # MissingTrustedTimeSource
    else
      if !isinstance(v, map) || v.find(0) == nil || type(v.find(1)) != 'int'    return 0x85   end
      self.trusted = [fabric.index, matter.Fabric.id64(v[0]), v[1]]
      self.next_read = matter.now()
    end
    self.report(device, [3])
    return self.save()
  end

  def set_zone(device, zones)
    if !isinstance(zones, list)   return 0x85   end
    if size(zones) > self.MAX_ZONES   return 0x89   end
    var before = [self.zone != nil ? self.zone : matter.zone()[1], self.name]
    if size(zones) == 0                 # back to the device's own settings
      self.zone = nil
      self.name = nil
      matter.zone_release()
    else
      var z = zones[0]
      if !isinstance(z, map) || type(z.find(0)) != 'int' || z.find(1) == nil    return 0x85   end
      var name = z.find(2, "")
      if type(name) != 'string'   return 0x85   end
      if z[0] < -43200 || z[0] > 50400 || size(name) > 64 || self.order(z[1]) != self.order(0)
        return 0x87
      end
      self.zone = z[0]
      self.name = name != "" ? name : nil
      matter.zone_hold(nil, false)
    end
    self.dst = []
    var after = self.zone != nil ? self.zone : matter.zone()[1]
    if after != before[0] || self.name != before[1]
      var w = matter.Tlv().st(7).int(0, after)
      if self.name != nil   w.str(1, self.name)   end
      self.event(device, 2, w)          # TimeZoneStatus
    end
    if self.zone != nil   self.event(device, 0)   end     # DSTTableEmpty
    self.report(device, [5, 6])
    var status = self.save()
    self.follow_zone(device, matter.time()[0])
    return status != 0 ? status : [3, matter.Tlv().st(1).bool(0, true).close()]
  end

  def set_dst(device, entries)
    if !isinstance(entries, list)   return 0x85   end
    if size(entries) > self.MAX_DST   return 0x89   end
    var free_from = ""                  # end of the entry before, nil when it has none
    var table = []
    for e : entries
      if !isinstance(e, map) || type(e.find(0)) != 'int' || e.find(1) == nil || !e.contains(2)   return 0x85   end
      var start = self.order(e[1])
      if free_from == nil || start < free_from    return 0x87   end
      free_from = e[2] != nil ? self.order(e[2]) : nil
      if free_from != nil && free_from <= start   return 0x87   end
      table.push({0: e[0], 1: e[1], 2: e[2]})
    end
    if self.zone == nil                 # it completes the zone the device already has
      self.zone = matter.zone()[1]
      matter.zone_hold(nil, false)
    end
    self.dst = table
    if size(table) == 0   self.event(device, 0)   end
    self.report(device, [6])
    var status = self.save()
    self.follow_zone(device, matter.time()[0])
    return status
  end

  # Drops expired DST entries and gives the clock the offset of now
  def follow_zone(device, utc)
    if self.zone != nil && !matter.zone()[0]    # Timezone, TimeStd or TimeDst was set since
      self.zone = nil
      self.name = nil
      self.dst = []
      self.save()
      self.report(device, [5, 6])
    end
    if utc == nil   return    end
    var active
    if self.zone != nil
      var expired = false
      while size(self.dst) > 0 && self.dst[0][2] != nil && self.order(self.dst[0][2]) <= self.order(utc)
        self.dst.remove(0)
        expired = true
      end
      if expired
        self.report(device, [6])
        if size(self.dst) == 0    self.event(device, 0)   end
      end
      var offset = self.dst_at(utc)
      active = offset != nil && offset != 0
      # Without a DST table local time is unknown to Matter, and the own settings go on
      matter.zone_hold(offset != nil ? self.zone + offset : nil, active)
      self.own = nil
    else
      var own = matter.zone()
      active = own[1] != own[2]
      if self.own != nil && (own[1] != self.own[1] || own[2] != self.own[2])    self.report(device, [5, 6])   end
      self.own = own
    end
    if self.active != nil && active != self.active
      self.event(device, 1, matter.Tlv().st(7).bool(0, active))
    end
    self.active = active
  end

  def poll(device)
    var now = matter.time()
    if now[1] != self.source
      self.source = now[1]
      self.report(device, [1, 2])
    end
    self.follow_zone(device, now[0])
    if now[1] == self.MANUAL || now[1] == self.NTP || now[1] == self.GPS    return    end
    var millis = matter.now()
    if self.trusted != nil && (millis - self.next_read) >= 0
      self.next_read = millis + self.RETRY
      device.client.read_time(self.trusted, / reports -> self.answered(device, reports))
    end
    if now[0] == nil && (millis - self.next_failure) >= 0
      self.next_failure = millis + self.REFRESH
      self.event(device, 3)             # TimeFailure
    end
  end

  # UTCTime and Granularity of the trusted time source, as attribute reports
  def answered(device, reports)
    var values = {}
    for r : reports
      var data = r.find(1)
      if data != nil    values[data[1].find(4)] = data.find(2)    end
    end
    var utc = values.find(0)
    var granularity = values.find(1, 0)
    if utc == nil || granularity == 0 || !matter.time_set(matter.Fabric.id64(utc))    return    end
    self.next_read = matter.now() + self.REFRESH
    self.accepted(device, granularity > 2 ? 2 : 1, true)
  end

  # A trusted time source leaves with its fabric
  def forget(device, index)
    if self.trusted == nil || self.trusted[0] != index    return    end
    self.trusted = nil
    self.save()
    self.event(device, 4)
    self.report(device, [3])
  end
end
