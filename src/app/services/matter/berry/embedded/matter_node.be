# The node of a build with the Matter camera. Its Camera device type makes Power Source, Time
# Synchronization, as server and client, TLS Certificate Management and TLS Client Management
# mandatory on the root endpoint (connectedhomeip data_model/1.6.1/device_types/Camera.xml and RootNodeDeviceType.xml).
# Without a camera endpoint the node is a plain Matter_Device. Only with USE_MATTER_CAMERA.

#@ solidify:Matter_PowerSource,weak
#@ solidify:Matter_NodeClient,weak
#@ solidify:Matter_CameraNode,weak

# One wired source for the whole node: the board's DC supply
class Matter_PowerSource : Matter_Cluster
  static var CLUSTER = 0x002F
  static var REVISION = 3
  static var FEATURES = 0x01          # Wired
  static var ATTRIBUTES = [0, 1, 2, 5, 0x1F]

  def read(device, session, attr, w, t)
    if attr == 0        w.uint(t, 1)  # Active
    elif attr == 1      w.uint(t, 0)  # Order: the first source
    elif attr == 2      w.str(t, "DC supply")
    elif attr == 5      w.uint(t, 1)  # DC
    elif attr == 0x1F
      w.arr(t)
      for e : device.endpoints    w.uint(nil, e.id)   end
      w.close()
    else
      return false
    end
    return true
  end
end

class Matter_NodeClient : Matter_Client
  # Reads UTCTime and Granularity from a trusted time source given as [fabric index, node id,
  # endpoint], when a session with that node exists. callback(reports) runs only with an answer.
  def read_time(target, callback)
    for s : self.device.sessions
      if s.fabric == nil || s.fabric.index != target[0] || s.peer_node != target[1] ||
         matter.max_message(s.ctx) == 0
        continue
      end
      var im = self.device.im
      im.next_exchange = (im.next_exchange + 1) & 0xFFFF
      var w = matter.Tlv().st(nil)
      w.arr(0)
      for attr : [0, 1]   matter.Report.path(w, nil, target[2], 0x0038, attr)   end
      w.close()
      w.bool(3, false)
      w.uint(0xFF, matter.Device.IM_REVISION)
      w.close()
      if matter.send(s.ctx, im.next_exchange, true, 1, 0x02, w.b, true)
        self.requests.push({'key': im.key(s.ctx, im.next_exchange), 'ctx': s.ctx, 'reads': true,
          'deadline': matter.now() + self.TIMEOUT,
          'callback': / status, reports -> reports != nil ? callback(reports) : nil})
      end
      return
    end
  end

  # Takes a ReportData for a read; every other answer goes to the commands
  def response(session, exchange, opcode, v)
    if opcode == 0x05
      var k = self.device.im.key(session.ctx, exchange)
      for r : self.requests
        if r.find('key') == k && r.find('reads')
          if !v.find(4, false)    self.device.im.send_status(session, exchange, true, 0)    end
          self.finish(r, 0, v.find(1, []))
          return true
        end
      end
    end
    return super(self).response(session, exchange, opcode, v)
  end
end

class Matter_CameraNode : Matter_Device
  var time, tls                       # nil without a camera endpoint

  def build_endpoints()
    super(self).build_endpoints()
    var camera = false
    for e : self.endpoints
      if e.device_types[0][0] == 0x0142   camera = true   end
    end
    if !camera    return    end
    var root = self.endpoints[0]
    self.client = matter.NodeClient(self)
    self.time = matter.TimeSync(root)
    self.tls = matter.TlsCertificates(root)
    root.device_types.push([0x0011, 1])
    root.clusters.push(matter.PowerSource(root))
    root.clusters.push(self.time)
    root.clusters.push(self.tls)
    root.clusters.push(matter.TlsClient(root, self.tls))
    root.clients = [0x0038]
  end

  def load_fabrics()
    super(self).load_fabrics()
    if self.tls == nil    return    end
    self.tls.load(self)
    self.time.load(self)
  end

  # Both ways a fabric ends: removed, or undone by the fail-safe before it was complete
  def forget(index)
    if self.tls == nil    return    end
    self.tls.forget(index)
    self.time.forget(self, index)
    for e : self.endpoints
      for c : e.clusters
        if c.id() == 0x0553   c.forget(self, index)   end
      end
    end
  end

  def remove_fabric(f)
    var pending = f == self.pending
    super(self).remove_fabric(f)
    if !pending   self.forget(f.index)    end
  end

  def failsafe_expired()
    var f = self.pending
    super(self).failsafe_expired()
    if f != nil && self.pending == nil    self.forget(f.index)    end
  end

  # Answers a command with a status of its cluster, which a handler cannot return. The handler
  # returns the nil this gives, as for an answer that comes later.
  def cluster_failure(session, exchange, cluster, command, code)
    var w = matter.Tlv().st(nil)
    w.bool(0, false)
    w.arr(1)
    w.st(nil)
    w.st(1)
    w.lst(0)
    w.uint(0, 0)
    w.uint(1, cluster)
    w.uint(2, command)
    w.close()
    w.st(1)
    w.uint(0, 1)
    w.uint(1, code)
    w.close()
    w.close()
    w.close()
    self.im.finish_invoke(session, exchange, false, w)
    return nil
  end
end
