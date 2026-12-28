# Interaction Model with one decoder: requests are read straight from the parsed TLV, for
# simple and complex requests alike, and reports are written attribute by attribute.

#@ solidify:Matter_Report,weak
#@ solidify:Matter_Subscription,weak
#@ solidify:Matter_IM,weak

# One report in progress, resumable across chunks through its cursor
class Matter_Report
  static var MESSAGE_OVERHEAD = 64
  static var TIMEOUT = 30000    # for the client to answer, or for a message to get out
  var im, session
  var exchange, initiator
  var sub
  var paths, path_at, current, ep_i, cluster_i, attr_i
  var pending             # element that did not fit the last chunk
  var queued              # the rest of a list that travels item by item
  var more                # the last chunk announced another
  var filtered, version_filters
  var event_paths, event_min, pending_event
  var opcode, message     # built, but there was no room to send it yet
  var deadline

  def init(im, session, exchange, initiator, sub, paths)
    self.im = im
    self.session = session
    self.exchange = exchange
    self.initiator = initiator
    self.sub = sub
    self.paths = paths
    self.path_at = 0
    self.ep_i = 0
    self.cluster_i = 0
    self.attr_i = 0
    self.more = false
    self.queued = []
    self.filtered = false
    self.event_min = 0
    self.deadline = matter.now() + self.TIMEOUT   # also when building the first message fails
  end

  # Takes what a read or subscribe request holds besides its attribute paths
  def set_request(v)
    self.filtered = v.find(3, false)
    self.version_filters = v.find(4)
    if v.find(1) != nil   self.event_paths = self.im.pack_paths(v[1], 1)    end
    for f : v.find(2, [])
      var least = f.find(1, 0)
      self.event_min = isinstance(least, bytes) ? least.get(0, 4) : least
    end
  end

  # A client already holding this version does not need the cluster again
  def known_version(ep, cluster)
    if self.version_filters == nil    return false    end
    var version = self.im.device.data_version(ep, cluster)
    for f : self.version_filters
      var p = f.find(0, {})
      if p.find(1) == ep && p.find(2) == cluster && f.find(1) == version
        return true
      end
    end
    return false
  end

  # Encodes the next event for this report, or nil when none is left
  def next_event()
    if self.event_paths == nil    return nil    end
    var device = self.im.device
    for event : device.events
      if event['number'] < self.event_min   continue    end
      self.event_min = event['number'] + 1
      if self.im.covers(self.event_paths, event['ep'], event['cluster'], event['id']) &&
         self.im.allowed(self.session, event['ep'], event['cluster'], 1)    # all of them need View
        var w = matter.Tlv().st(nil)
        w.st(1)
        w.lst(0)
        w.uint(1, event['ep'])
        w.uint(2, event['cluster'])
        w.uint(3, event['id'])
        w.close()
        w.u64(1, matter.Fabric.id64(event['number']))
        w.uint(2, event['priority'])
        w.u64(4, matter.Fabric.id64(event['time']))
        w.raw(event['data'])
        w.close()
        w.close()
        return w.b
      end
    end
    if self.event_min < device.next_event   self.event_min = device.next_event    end
    return nil
  end

  # Writes the path of one attribute
  static def path(w, t, ep, cluster, attr)
    w.lst(t)
    w.uint(2, ep)
    w.uint(3, cluster)
    w.uint(4, attr)
    w.close()
  end

  # One attribute report element around an encoded value. A null list index appends an item.
  def data_element(ep, cluster, attr, value, append)
    var w = matter.Tlv().st(nil)
    w.st(1)
    w.uint(0, self.im.device.data_version(ep, cluster))
    w.lst(1)
    w.uint(2, ep)
    w.uint(3, cluster)
    w.uint(4, attr)
    if append   w.null(5)   end
    w.close()
    w.raw(value)
    w.close()
    w.close()
    return w.b
  end

  # A list too long for one message goes as an empty list followed by appended items
  def split_list(ep, cluster, attr, value, limit)
    var items = matter.tlv_items(value)
    if items == nil   return nil    end
    for item : items
      if size(item) > limit   return nil    end
    end
    for item : items
      self.queued.push(self.data_element(ep, cluster, attr, item, true))
    end
    return self.data_element(ep, cluster, attr, matter.Tlv().arr(2).close().b, false)
  end

  # Encodes one attribute report element, or nil when a wildcard skips it
  def encode(ep, cluster, attr, concrete)
    var device = self.im.device
    var w = matter.Tlv().st(nil)
    var obj = device.find_cluster(ep, cluster)
    var value = matter.Tlv()
    var status = 0
    if obj != nil && self.known_version(ep, cluster)    return nil    end
    self.session.filtered = self.filtered
    if !self.im.allowed(self.session, ep, cluster, obj != nil ? obj.read_privilege(attr) : 1)
      status = 0x7E                 # also for what does not exist, which is none of its business
    elif obj == nil
      status = device.find_endpoint(ep) == nil ? 0x7F : 0xC3
    elif !obj.read_global(device, self.session, attr, value, 2)
      status = 0x86
    elif size(value.b) + self.MESSAGE_OVERHEAD > matter.max_message(self.session.ctx)
      var first = self.split_list(ep, cluster, attr, value.b, matter.max_message(self.session.ctx) - self.MESSAGE_OVERHEAD)
      if first != nil   return first    end
      status = 0x89
    end
    if status != 0
      if !concrete    return nil    end
      w.st(0)
      self.path(w, 0, ep, cluster, attr)
      w.st(1)
      w.uint(0, status)
      w.close()
      w.close()
    else
      w.st(1)
      w.uint(0, device.data_version(ep, cluster))
      self.path(w, 1, ep, cluster, attr)
      w.raw(value.b)
      w.close()
    end
    w.close()
    return w.b
  end

  def next_path()
    self.path_at += self.im.PATH_SIZE
    self.current = nil
    self.ep_i = 0
  end

  # Returns the next element, advancing the cursor over paths and wildcards
  def next_element()
    var device = self.im.device
    if size(self.queued) > 0
      return self.queued.pop(0)
    end
    while self.path_at < size(self.paths)
      if self.current == nil    self.current = self.im.unpack_path(self.paths, self.path_at)    end
      var p = self.current
      var ep_want = p.find(2)
      var cluster_want = p.find(3)
      var attr_want = p.find(4)
      if ep_want != nil && cluster_want != nil && attr_want != nil
        self.next_path()
        var e = self.encode(ep_want, cluster_want, attr_want, true)
        if e != nil   return e   end
        continue
      end
      var endpoints = device.endpoints
      if self.ep_i >= size(endpoints)
        self.next_path()
        continue
      end
      var ep = endpoints[self.ep_i]
      if ep_want != nil && ep.id != ep_want
        self.ep_i += 1
        continue
      end
      if self.cluster_i >= size(ep.clusters)
        self.ep_i += 1
        self.cluster_i = 0
        continue
      end
      var cluster = ep.clusters[self.cluster_i]
      if cluster_want != nil && cluster.id() != cluster_want
        self.cluster_i += 1
        continue
      end
      var attrs = cluster.all_attributes()
      if self.attr_i >= size(attrs)
        self.cluster_i += 1
        self.attr_i = 0
        continue
      end
      var attr = attrs[self.attr_i]
      self.attr_i += 1
      if attr_want == nil || attr == attr_want
        var e = self.encode(ep.id, cluster.id(), attr, false)
        if e != nil   return e   end
      end
    end
    return nil
  end

  # Builds the next chunk and sends it
  def send_chunk()
    var limit = matter.max_message(self.session.ctx) - 16
    var w = matter.Tlv().st(nil)
    if self.sub != nil    w.uint(0, self.sub.id)    end
    w.arr(1)
    var more = false
    while true
      var e = self.pending
      self.pending = nil
      if e == nil   e = self.next_element()   end
      if e == nil   break   end
      if size(w.b) + size(e) > limit
        if size(w.b) > 16
          self.pending = e
          more = true
          break
        end
        continue                    # A value this large already became a status in encode()
      end
      w.raw(e)
    end
    w.close()
    if self.event_paths != nil && !more
      w.arr(2)
      while true
        var e = self.pending_event
        self.pending_event = nil
        if e == nil   e = self.next_event()   end
        if e == nil   break   end
        if size(w.b) + size(e) > limit
          self.pending_event = e
          more = true
          break
        end
        w.raw(e)
      end
      w.close()
    end
    self.more = more
    if more
      w.bool(3, true)
    elif self.sub == nil
      w.bool(4, true)               # A read ends without a status response
    end
    w.uint(0xFF, matter.Device.IM_REVISION)
    w.close()
    self.send(0x05, w.b)
  end

  # Sends a message of this report. Without room for it, the next tick tries again.
  def send(opcode, message)
    self.opcode = opcode
    self.message = message
    self.deadline = matter.now() + self.TIMEOUT
    self.retry()
  end

  def retry()
    if matter.send(self.session.ctx, self.exchange, self.initiator, 1, self.opcode, self.message, true)
      self.message = nil
      self.im.sent(self)
    end
  end
end

class Matter_Subscription
  var id, session, paths, floor_ms, ceiling_ms
  var dirty               # paths that changed since the last report was built
  var last_report, active, event_min, filtered, event_paths
  var report              # the one in progress
  var resuming            # restored after a restart, and owes the client a full report

  def init(id, session, paths, floor_s, ceiling_s, now)
    self.id = id
    self.session = session
    self.paths = paths
    self.floor_ms = floor_s * 1000
    self.ceiling_ms = ceiling_s * 1000
    self.dirty = bytes()
    self.last_report = now
    self.active = false
    self.event_min = 0
  end
end

class Matter_IM
  static var MAX_SUBSCRIPTIONS = 15     # three for each fabric, as CapabilityMinima says
  static var MAX_REPORTS = 4            # that this device starts at a time, as in connectedhomeip
  static var MAX_ITEMS = 600            # TLV items of a message: every path that fits a datagram
  static var PATH_SIZE = 11
  static var TIMED_REQUEST = 0x0A

  var device
  var reports             # by context and exchange
  var subs
  var timed               # by context and exchange: deadline
  var next_exchange, next_sub

  def init(device)
    import crypto
    self.device = device
    self.reports = {}
    self.subs = []
    self.timed = {}
    self.next_exchange = crypto.random(2).get(0, 2)
    self.next_sub = crypto.random(4).get(0, 4) & 0x7FFFFFFF
  end

  static def key(ctx, exchange)
    return (ctx << 16) | exchange
  end

  # Tests whether an entry's subject means this peer: its node id, or a CASE Authenticated Tag, which
  # is FFFFFFFD above its identifier and the lowest version that counts
  static def is_subject(subject, session)
    var id = matter.Fabric.id64(subject)
    if id == session.peer_node    return true   end
    if id[4..7] != bytes("FDFFFFFF")    return false    end
    for cat : session.cats
      if ((cat >> 16) & 0xFFFF) == id.get(2, 2) && (cat & 0xFFFF) >= id.get(0, 2)   return true   end
    end
    return false
  end

  # Tests whether an entry's target covers a cluster: by cluster, endpoint or device type
  def is_target(target, ep, cluster)
    if target.find(0) != nil && target[0] != cluster    return false    end
    if target.find(1) != nil && target[1] != ep   return false    end
    if target.find(2) == nil    return true   end
    var e = self.device.find_endpoint(ep)
    if e != nil
      for kind : e.device_types
        if kind[0] == target[2]   return true   end
      end
    end
    return false
  end

  # True when an entry of the fabric grants this subject the privilege on this path
  def granted(session, ep, cluster, privilege)
    for e : session.fabric.acl
      if e[1] < privilege || e[2] != 2    continue    end
      var subjects = e.find(3)
      var subject_ok = subjects == nil || size(subjects) == 0
      if !subject_ok
        for s : subjects
          if self.is_subject(s, session)    subject_ok = true   end
        end
      end
      if !subject_ok    continue    end
      var targets = e.find(4)
      if targets == nil || size(targets) == 0   return true   end
      for target : targets
        if self.is_target(target, ep, cluster)    return true   end
      end
    end
    return false
  end

  # The single access decision for every read, write, invoke and event. PASE is implicitly
  # administrator, and ends with commissioning.
  def allowed(session, ep, cluster, privilege)
    return session.pase || self.granted(session, ep, cluster, privilege)
  end

  # Logs a refused write or command; reads with wildcards meet refusals all the time
  static def log_denied(session, ep, cluster, privilege)
    log(format("MTR: Access denied for fabric %i, endpoint %s cluster 0x%04X needs privilege %i",
      session.fabric.index, str(ep), cluster, privilege), 2)
  end

  def send_status(session, exchange, initiator, code)
    var w = matter.Tlv().st(nil)
    w.uint(0, code)
    w.uint(0xFF, matter.Device.IM_REVISION)
    w.close()
    matter.send(session.ctx, exchange, initiator, 1, 0x01, w.b, true)
  end

  def message(session, exchange, peer_initiator, opcode, payload)
    var initiator = !peer_initiator
    var v = matter.tlv(payload, self.MAX_ITEMS)
    if !isinstance(v, map)
      return self.send_status(session, exchange, initiator, 0x80)
    end
    # The answer to a command this device sent
    var client = self.device.client
    if !peer_initiator && client != nil && client.response(session, exchange, opcode, v)
      return
    end
    if   opcode == 0x01   self.status_response(session, exchange, initiator, v)
    elif opcode == 0x02   self.read(session, exchange, initiator, v)
    elif opcode == 0x03   self.subscribe(session, exchange, initiator, v)
    elif opcode == 0x06   self.write(session, exchange, initiator, v)
    elif opcode == 0x08   self.invoke(session, exchange, initiator, v)
    elif opcode == self.TIMED_REQUEST
      self.timed[self.key(session.ctx, exchange)] = matter.now() + (v.find(0, 0) & 0xFFFF)
      self.send_status(session, exchange, initiator, 0)
    else
      self.send_status(session, exchange, initiator, 0x80)
    end
  end

  # Registers a report and sends its first chunk
  def start(report)
    var k = self.key(report.session.ctx, report.exchange)
    if self.reports.find(k) != nil    self.abandon(self.reports[k])   end
    self.reports[k] = report
    if report.sub != nil    report.sub.report = report    end
    report.send_chunk()
  end

  def finish(report)
    self.reports.remove(self.key(report.session.ctx, report.exchange))
    if report.sub != nil    report.sub.report = nil   end
  end

  # Gives up a report, and with it the subscription it was for
  def abandon(report)
    if report.sub != nil    self.end_subscriptions([report.sub])    else self.finish(report)    end
  end

  # Ends subscriptions, with one save for each fabric
  def end_subscriptions(ended)
    var fabrics = []
    for sub : ended
      var f = sub.session.fabric
      if self.forget(sub) && f != nil && fabrics.find(f) == nil   fabrics.push(f)   end
    end
    for f : fabrics   self.device.save_sessions(f)    end
  end

  # Returns whether the subscription was in the stored record
  def forget(sub)
    log("MTR: Subscription ended", 2)
    if sub.report != nil    self.finish(sub.report)   end
    self.subs.remove(self.subs.find(sub))
    return sub.active
  end

  # What follows when a message of a report is out
  def sent(report)
    var sub = report.sub
    if report.opcode == 0x04
      self.finish(report)
      sub.active = true
      log("MTR: Subscription established with " + str(size(sub.paths) / self.PATH_SIZE) +
        " paths, reports at least every " + str(sub.ceiling_ms / 1000) + " s", 2)
      if sub.session.fabric != nil    self.device.save_sessions(sub.session.fabric)   end
    elif report.more
      return
    elif sub == nil
      self.finish(report)               # a read ends without an answer
    else
      sub.last_report = matter.now()
    end
  end

  # A peer continues a chunked report, or has all of one for a subscription
  def status_response(session, exchange, initiator, v)
    var report = self.reports.find(self.key(session.ctx, exchange))
    if report == nil || report.message != nil   return    end
    # A client can also refuse a resumed subscription it no longer knows
    if v.find(0, 0) != 0    return self.abandon(report)   end
    if report.more    return report.send_chunk()    end
    var sub = report.sub
    sub.event_min = report.event_min
    if sub.active   return self.finish(report)    end
    var w = matter.Tlv().st(nil)
    w.uint(0, sub.id)
    w.uint(2, sub.ceiling_ms / 1000)
    w.uint(0xFF, matter.Device.IM_REVISION)
    w.close()
    report.send(0x04, w.b)
  end

  def read(session, exchange, initiator, v)
    var report = matter.Report(self, session, exchange, initiator, nil, self.pack_paths(v.find(0, []), 2))
    report.set_request(v)
    self.start(report)
  end

  def subscribe(session, exchange, initiator, v)
    if !v.find(0, false)                # KeepSubscriptions: the others of this node, on any session
      var replaced = []
      for sub : self.subs
        if sub.session.fabric == session.fabric && sub.session.peer_node == session.peer_node
          replaced.push(sub)
        end
      end
      self.end_subscriptions(replaced)
    end
    if size(self.subs) >= self.MAX_SUBSCRIPTIONS
      return self.send_status(session, exchange, initiator, 0x89)
    end
    var floor_s = v.find(1, 0)
    var ceiling_s = v.find(2, 60)
    if ceiling_s < floor_s    ceiling_s = floor_s   end
    self.next_sub = (self.next_sub + 1) & 0x7FFFFFFF
    var sub = matter.Subscription(self.next_sub, session, self.pack_paths(v.find(3, []), 2), floor_s, ceiling_s, matter.now())
    var report = matter.Report(self, session, exchange, initiator, sub, sub.paths)
    # The same fields as in a read, under other tags
    report.set_request({1: v.find(4), 2: v.find(5, []), 3: v.find(7, false), 4: v.find(8)})
    sub.filtered = report.filtered
    sub.event_paths = report.event_paths
    sub.event_min = report.event_min
    self.subs.push(sub)
    self.start(report)
  end

  # Tests that each item names an endpoint, a cluster and an attribute or command, with tags from `first`
  static def concrete(items, path, first)
    for item : items
      var p = isinstance(item, map) ? item.find(path) : nil
      if !isinstance(p, map)    return false    end
      for tag : first .. first + 2
        if type(p.find(tag)) != 'int'   return false    end
      end
    end
    return true
  end

  def write(session, exchange, initiator, v)
    var device = self.device
    var refused = self.check_timed(session, exchange, v.find(1, false))
    if refused != 0   return self.send_status(session, exchange, initiator, refused)    end
    if session.acl_exchange != exchange   # an earlier list that never got complete
      session.new_acl = nil
      session.acl_exchange = exchange
    end
    if !self.concrete(v.find(2, []), 1, 2)
      session.new_acl = 0x80
      return self.send_status(session, exchange, initiator, 0x80)
    end
    var results = []
    for item : v.find(2, [])
      var p = item.find(1, {})
      var ep = p.find(2)
      var cluster = p.find(3)
      var attr = p.find(4)
      var obj = device.find_cluster(ep, cluster)
      var privilege = obj != nil ? obj.write_privilege(attr) : 1
      var status
      if !self.allowed(session, ep, cluster, privilege)
        self.log_denied(session, ep, cluster, privilege)
        status = 0x7E
      elif obj == nil
        status = device.find_endpoint(ep) == nil ? 0x7F : 0xC3
      else
        session.write_path = p
        status = obj.write(device, session, attr, item.find(2))
      end
      if status == 0 && cluster != matter.AccessControl.CLUSTER   device.changed(ep, cluster, attr)   end
      results.push([ep, cluster, attr, status])
    end
    if !v.find(3, false)                # the last message of this write
      if isinstance(session.new_acl, list)
        # Another administrator may have taken the right away since the first message
        if self.allowed(session, 0, matter.AccessControl.CLUSTER, 5) && device.set_acl(session.fabric, session.new_acl)
          device.changed(0, matter.AccessControl.CLUSTER, 0)
        else
          for r : results
            if r[1] == matter.AccessControl.CLUSTER && r[3] == 0    r[3] = 1    end
          end
        end
      end
      session.new_acl = nil
    end
    var w = matter.Tlv().st(nil)
    w.arr(0)
    for r : results
      w.st(nil)
      matter.Report.path(w, 0, r[0], r[1], r[2])
      w.st(1)
      w.uint(0, r[3])
      w.close()
      w.close()
    end
    w.close()
    w.uint(0xFF, matter.Device.IM_REVISION)
    w.close()
    if !v.find(0, false)
      matter.send(session.ctx, exchange, initiator, 1, 0x07, w.b, true)
    end
  end

  # Compares what an action says about a timed request with the one before it. Returns a status.
  def check_timed(session, exchange, timed)
    var k = self.key(session.ctx, exchange)
    var deadline = self.timed.find(k)
    if deadline != nil
      self.timed.remove(k)
      if (matter.now() - deadline) > 0    return 0x94   end     # Timeout
    end
    return (deadline != nil) == timed ? 0 : 0xC9                # TimedRequestMismatch
  end

  # Handlers return a status, or nil when they answer later through finish_invoke
  def invoke(session, exchange, initiator, v)
    var timed = v.find(1, false)
    var refused = self.check_timed(session, exchange, timed)
    if refused == 0 && !self.concrete(v.find(2, []), 0, 0)    refused = 0x80    end
    if refused != 0   return self.send_status(session, exchange, initiator, refused)    end
    var device = self.device
    var w = matter.Tlv().st(nil)
    w.bool(0, false)
    w.arr(1)
    var deferred = false
    for item : v.find(2, [])
      var p = item.find(0, {})
      var ep = p.find(0)
      var cluster = p.find(1)
      var command = p.find(2)
      var obj = device.find_cluster(ep, cluster)
      var privilege = obj != nil ? obj.invoke_privilege(command) : 3
      var result
      if !self.allowed(session, ep, cluster, privilege)
        self.log_denied(session, ep, cluster, privilege)
        result = 0x7E
      elif obj == nil
        result = device.find_endpoint(ep) == nil ? 0x7F : 0xC3
      elif obj.needs_timed(command) && !timed
        result = 0xC6
      else
        result = obj.invoke(device, session, command, item.find(1, {}), exchange)
      end
      log(format("MTR: Command endpoint %i cluster 0x%04X command 0x%02X", ep, cluster, command), 2)
      if result == nil
        deferred = true
      else
        self.encode_result(w, ep, cluster, command, result)
      end
    end
    if !deferred
      self.finish_invoke(session, exchange, initiator, w)
    end
  end

  # Writes one invoke result: a status int, or [response command, fields writer]
  def encode_result(w, ep, cluster, command, result)
    w.st(nil)
    if isinstance(result, list)
      w.st(0)
      w.lst(0)
      w.uint(0, ep)
      w.uint(1, cluster)
      w.uint(2, result[0])
      w.close()
      w.raw(result[1].b)
      w.close()
    else
      w.st(1)
      w.lst(0)
      w.uint(0, ep)
      w.uint(1, cluster)
      w.uint(2, command)
      w.close()
      w.st(1)
      w.uint(0, result)
      w.close()
      w.close()
    end
    w.close()
  end

  # Answers a command whose handler returned nil once its result exists
  def deferred_response(session, exchange, ep, cluster, result)
    var w = matter.Tlv().st(nil)
    w.bool(0, false)
    w.arr(1)
    self.encode_result(w, ep, cluster, 0, result)
    self.finish_invoke(session, exchange, false, w)
  end

  # Completes an invoke response, immediately or from a deferred handler
  def finish_invoke(session, exchange, initiator, w)
    w.close()
    w.uint(0xFF, matter.Device.IM_REVISION)
    w.close()
    matter.send(session.ctx, exchange, initiator, 1, 0x09, w.b, true)
  end

  # A path takes PATH_SIZE bytes: which parts it names, and the endpoint, cluster, and attribute or
  # event. A map would take some 140 bytes as long as the subscription lives.
  static def add_path(out, ep, cluster, item)
    out.add((ep != nil ? 1 : 0) | (cluster != nil ? 2 : 0) | (item != nil ? 4 : 0), 1)
    out.add(ep != nil ? ep : 0, 2)
    out.add(cluster != nil ? cluster : 0, 4)
    out.add(item != nil ? item : 0, 4)
  end

  # Packs the paths of a request, whose endpoint has the tag `first`
  static def pack_paths(paths, first)
    var out = bytes()
    for p : paths   _class.add_path(out, p.find(first), p.find(first + 1), p.find(first + 2))    end
    return out
  end

  # The attribute path at an offset, as a request has it
  static def unpack_path(packed, at)
    var flags = packed[at]
    var p = {}
    if (flags & 1) != 0   p[2] = packed.get(at + 1, 2)    end
    if (flags & 2) != 0   p[3] = packed.get(at + 3, 4)    end
    if (flags & 4) != 0   p[4] = packed.get(at + 7, 4)    end
    return p
  end

  # Tests whether one of the packed paths covers an attribute or event
  static def covers(packed, ep, cluster, item)
    var at = 0
    while at < size(packed)
      var flags = packed[at]
      if ((flags & 1) == 0 || packed.get(at + 1, 2) == ep) && ((flags & 2) == 0 || packed.get(at + 3, 4) == cluster) &&
         ((flags & 4) == 0 || packed.get(at + 7, 4) == item)
        return true
      end
      at += _class.PATH_SIZE
    end
    return false
  end

  def changed(ep, cluster, attr)
    for sub : self.subs
      if self.covers(sub.paths, ep, cluster, attr) && !self.covers(sub.dirty, ep, cluster, attr)
        self.add_path(sub.dirty, ep, cluster, attr)
      end
    end
  end

  # Ends everything on a session. Saving is up to the caller.
  def drop_session_subscriptions(ctx)
    for sub : self.subs.copy()
      if sub.session.ctx == ctx   self.forget(sub)    end
    end
    for report : self.running()
      if report.session.ctx == ctx    self.finish(report)   end
    end
  end

  # The reports in progress, as a list that may outlive them
  def running()
    var out = []
    for report : self.reports   out.push(report)    end
    return out
  end

  # A message was not acknowledged. What else goes on with that peer has its own messages.
  def delivery_failed(ctx, exchange)
    var session = self.device.find_session(ctx)
    if session != nil && session.acl_exchange == exchange   session.new_acl = nil   end
    var report = self.reports.find(self.key(ctx, exchange))
    if report != nil    self.abandon(report)    end
  end

  # Sends changes after the floor interval and keep-alives before the ceiling
  def tick(now)
    var ended = []
    for sub : self.subs                   # Their session was evicted
      if matter.max_message(sub.session.ctx) == 0   ended.push(sub)   end
    end
    self.end_subscriptions(ended)
    var started = 0
    for report : self.running()
      if (now - report.deadline) >= 0 || matter.max_message(report.session.ctx) == 0
        self.abandon(report)
      else
        if report.initiator   started += 1    end
        if report.message != nil    report.retry()    end
      end
    end
    var network_ready = matter.network_ready()
    for sub : self.subs.copy()
      if started >= self.MAX_REPORTS    break   end
      if !sub.active || sub.report != nil || (sub.resuming == true && !network_ready)   continue    end
      var since = now - sub.last_report
      var event_due = sub.event_paths != nil && self.device.next_event > sub.event_min
      var due = ((size(sub.dirty) > 0 || event_due) && since >= sub.floor_ms) || since >= sub.ceiling_ms
      # Everything may have changed while the device restarted, so a resumed client gets all of it
      var resume = sub.resuming == true
      if !due && !resume    continue    end
      # The others come first next time
      self.subs.remove(self.subs.find(sub))
      self.subs.push(sub)
      started += 1
      if resume   log("MTR: Subscription resumed on fabric " + str(sub.session.fabric.index), 2)    end
      self.next_exchange = (self.next_exchange + 1) & 0xFFFF
      var report = matter.Report(self, sub.session, self.next_exchange, true, sub, resume ? sub.paths : sub.dirty)
      report.filtered = sub.filtered
      report.event_paths = sub.event_paths
      report.event_min = sub.event_min
      sub.resuming = false
      sub.dirty = bytes()
      self.start(report)
    end
    # An action that comes too late still learns why
    var expired = []
    for k : self.timed.keys()
      if (now - self.timed[k]) > 10000    expired.push(k)   end
    end
    for k : expired   self.timed.remove(k)    end
  end
end
