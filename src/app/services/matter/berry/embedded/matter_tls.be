# TLS Certificate Management and TLS Client Management on the root node of a Matter camera. They
# store what a controller provisions for a later consumer, such as Push AV Stream Transport, which
# does not exist here yet. Only with USE_MATTER_CAMERA. Checks and their order follow
# connectedhomeip's TLSCertificateManagementCluster.cpp and TLSClientManagementCluster.cpp.

#@ solidify:Matter_TlsCertificates,weak
#@ solidify:Matter_TlsClient,weak

# Each fabric has a record "tls<index>" with its ids, client keys and endpoints, and each
# certificate a file of its own, "root<id>" or "client<id>". Ids are unique across fabrics.
# Private keys stay in that record: no response, attribute or log line carries one.
class Matter_TlsCertificates : Matter_Cluster
  static var CLUSTER = 0x0801
  static var INVOKE_PRIVILEGE = 5
  static var ATTRIBUTES = [0, 1, 2, 3]
  static var ACCEPTED = [0, 2, 4, 6, 7, 9, 0x0A, 0x0C, 0x0E]
  static var GENERATED = [1, 3, 5, 8, 0x0B, 0x0D]
  static var OPERATE = [2, 4, 0x0A, 0x0C]
  # Per fabric, the least the specification allows
  static var MAX_ROOTS = 5
  static var MAX_CLIENTS = 2
  static var MAX_CERTIFICATE = 3000
  static var MAX_INTERMEDIATES = 10
  static var MAX_CHAIN = 31000        # one client's certificates in a message
  static var MAX_ID = 65534
  static var OVERHEAD = 128           # a message around its list of certificates
  static var RECORD = "tls"
  static var IDS = "tlsids"

  # By fabric index: {1: root ids, 2: clients as {0: id, 1: private key, 2: has a certificate},
  # 3: endpoints as {0: id, 1: host name, 2: port, 3: root id, 4: client id or nil}}
  var records
  var next_ids                        # by tag of the record

  # Records of a fabric that is gone, such as one a restart left uncommissioned, are removed
  def load(device)
    self.records = {}
    for index : 1 .. device.MAX_FABRICS
      var stored = matter.store_load(self.RECORD + str(index))
      var v = stored != nil ? matter.tlv(stored) : nil
      if !isinstance(v, map)    continue    end
      self.records[index] = v
      var known = false
      for f : device.fabrics
        if f.index == index   known = true    end
      end
      if !known   self.forget(index)    end
    end
    var stored = matter.store_load(self.IDS)
    self.next_ids = stored != nil ? matter.tlv(stored) : nil
    if !isinstance(self.next_ids, map)    self.next_ids = {1: 0, 2: 0, 3: 0}    end
  end

  def record(index)
    var r = self.records.find(index)
    return r != nil ? r : {1: [], 2: [], 3: []}
  end

  def save(index, r)
    var w = matter.Tlv().st(nil)
    self.int_list(w, 1, r[1])
    w.arr(2)
    for c : r[2]    w.st(nil).uint(0, c[0]).bin(1, c[1]).bool(2, c[2]).close()    end
    w.close()
    w.arr(3)
    for e : r[3]
      w.st(nil).uint(0, e[0]).bin(1, e[1]).uint(2, e[2]).uint(3, e[3])
      if e[4] != nil    w.uint(4, e[4])   else w.null(4)    end
      w.close()
    end
    w.close()
    w.close()
    if !matter.store_save(self.RECORD + str(index), w.b)    return false    end
    self.records[index] = r
    return true
  end

  # The next free id of a kind, which is the tag of its list in a record. Ids rise, so one that was
  # removed does not come back soon.
  def new_id(kind)
    var used = {}
    for r : self.records
      for item : r[kind]    used[isinstance(item, map) ? item[0] : item] = true   end
    end
    var id = self.next_ids[kind]
    while used.contains(id)   id = id < self.MAX_ID ? id + 1 : 0    end
    self.next_ids[kind] = id < self.MAX_ID ? id + 1 : 0
    var w = matter.Tlv().st(nil)
    for k : 1 .. 3    w.uint(k, self.next_ids[k])   end
    matter.store_save(self.IDS, w.close().b)
    return id
  end

  # Removes everything of a fabric
  def forget(index)
    var r = self.records.find(index)
    if r == nil   return    end
    matter.store_remove(self.RECORD + str(index))
    for id : r[1]   matter.store_remove("root" + str(id))   end
    for c : r[2]    matter.store_remove("client" + str(c[0]))   end
    self.records.remove(index)
  end

  # Finds a client certificate or an endpoint of a record by its id
  static def entry(entries, id)
    for e : entries
      if e[0] == id   return e    end
    end
    return nil
  end

  static def copy(entries)
    var out = []
    for e : entries   out.push(e)   end
    return out
  end

  # A client's stored certificates as {1: its own, 2: intermediates}, or nil before it has any
  static def chain(id)
    var stored = matter.store_load("client" + str(id))
    return stored != nil ? matter.tlv(stored) : nil
  end

  # The certificate a fabric knows under an id. Kind 1 is a root, kind 2 a client.
  def certificate(kind, id)
    if kind == 1    return matter.store_load("root" + str(id))   end
    var v = self.chain(id)
    return v != nil ? v[1] : nil
  end

  static def ids(r, kind)
    if kind == 1    return r[1]   end
    var out = []
    for c : r[2]    out.push(c[0])    end
    return out
  end

  def reports(device, attr)
    device.changed(self.endpoint.id, self.CLUSTER, attr)
  end

  def invoke_privilege(command)
    return self.OPERATE.find(command) != nil ? 3 : self.INVOKE_PRIVILEGE
  end

  # Every command here is a large message and acts for one fabric. Gives a status, or nil.
  static def refused(session, fields)
    if matter.transport(session.ctx) != 2   return 0xD1   end     # InvalidTransportType
    if session.fabric == nil    return 0x7E   end
    return isinstance(fields, map) ? nil : 0x85
  end

  # Checks an id field: a status, or nil when it is fine. Null passes where a command allows it.
  static def bad_id(fields, tag, nullable)
    if !fields.contains(tag)    return 0x85   end
    var id = fields[tag]
    if id == nil && nullable    return nil    end
    if type(id) != 'int'    return 0x85   end
    return id < 0 || id > 65534 ? 0x87 : nil
  end

  def write_certificate(w, kind, id, index, certificates)
    w.st(nil)
    w.uint(0, id)
    if certificates
      if kind == 1    w.bin(1, self.certificate(1, id))
      else
        var v = self.chain(id)
        if v != nil   w.bin(1, v[1])    else w.null(1)    end
        w.arr(2)
        if v != nil
          for c : v[2]    w.bin(nil, c)   end
        end
        w.close()
      end
    end
    w.uint(0xFE, index)
    w.close()
  end

  # Lists certificates, each complete or by its id only
  def list(t, kind, ids, index, certificates)
    var w = matter.Tlv().arr(t)
    for id : ids    self.write_certificate(w, kind, id, index, certificates)    end
    return w.close()
  end

  def fits(session, w)
    return size(w.b) + self.OVERHEAD <= matter.max_message(session.ctx)
  end

  # Only the accessing fabric's entries exist for a client. The certificates are optional fields,
  # sent when the session carries large messages and all of them fit one.
  def read(device, session, attr, w, t)
    if attr == 0      w.uint(t, self.MAX_ROOTS)
    elif attr == 2    w.uint(t, self.MAX_CLIENTS)
    elif attr == 1 || attr == 3
      var kind = attr == 1 ? 1 : 2
      var index = session.fabric != nil ? session.fabric.index : 0
      var ids = self.ids(self.record(index), kind)
      var large = matter.transport(session.ctx) == 2
      var out = self.list(t, kind, ids, index, large)
      if large && !self.fits(session, out)    out = self.list(t, kind, ids, index, false)   end
      w.raw(out.b)
    else
      return false
    end
    return true
  end

  def invoke(device, session, command, fields, exchange)
    if self.ACCEPTED.find(command) == nil   return 0x81   end
    var status = self.refused(session, fields)
    if status != nil    return status   end
    var index = session.fabric.index
    if command == 0         return self.provision_root(device, index, fields)
    elif command == 7       return self.client_csr(device, index, fields)
    elif command == 9       return self.provision_client(device, index, fields)
    elif command == 2       return self.find(session, index, fields, 1, 3)
    elif command == 0x0A    return self.find(session, index, fields, 2, 0x0B)
    elif command == 4       return self.lookup(index, fields, 1, 5)
    elif command == 0x0C    return self.lookup(index, fields, 2, 0x0D)
    elif command == 6       return self.remove(device, index, fields, 1)
    end
    return self.remove(device, index, fields, 2)
  end

  # The id a fabric stored a certificate under, or nil
  def id_of(r, kind, certificate)
    for id : self.ids(r, kind)
      if self.certificate(kind, id) == certificate    return id   end
    end
    return nil
  end

  def provision_root(device, index, fields)
    var certificate = fields.find(0)
    if !isinstance(certificate, bytes)    return 0x85   end
    if size(certificate) > self.MAX_CERTIFICATE   return 0x87   end
    var bad = self.bad_id(fields, 1, true)
    if bad != nil   return bad    end
    var r = self.record(index)
    if self.id_of(r, 1, certificate) != nil   return 0xD0   end     # AlreadyExists
    var id = fields[1]
    if id == nil && size(r[1]) >= self.MAX_ROOTS    return 0x89   end
    if id != nil && r[1].find(id) == nil    return 0x8B   end
    if matter.x509_key(certificate) == nil    return 0xCF   end     # DynamicConstraintError
    var added = id == nil
    if added    id = self.new_id(1)   end
    var name = "root" + str(id)
    if !matter.store_save(name, certificate)    return 1    end
    if added && !self.save(index, {1: r[1] + [id], 2: r[2], 3: r[3]})
      matter.store_remove(name)
      return 1
    end
    self.reports(device, 1)
    return [1, matter.Tlv().st(1).uint(0, id).close()]
  end

  def find(session, index, fields, kind, response)
    var bad = self.bad_id(fields, 0, true)
    if bad != nil   return bad    end
    var ids = self.ids(self.record(index), kind)
    if fields[0] != nil   ids = ids.find(fields[0]) != nil ? [fields[0]] : []   end
    if size(ids) == 0   return 0x8B   end
    var out = self.list(0, kind, ids, index, true)
    if !self.fits(session, out)   return 0x89   end     # one id at a time fits
    return [response, matter.Tlv().st(1).raw(out.b).close()]
  end

  # Fingerprints here are SHA-256 of the certificate
  def lookup(index, fields, kind, response)
    import crypto
    var fingerprint = fields.find(0)
    if !isinstance(fingerprint, bytes)    return 0x85   end
    if size(fingerprint) > 64   return 0x87   end
    for id : self.ids(self.record(index), kind)
      var certificate = self.certificate(kind, id)
      if certificate != nil && crypto.SHA256().update(certificate).out() == fingerprint
        return [response, matter.Tlv().st(1).uint(0, id).close()]
      end
    end
    return 0x8B
  end

  # An endpoint keeps what it refers to: the client certificate is field 4 of it, the root field 3
  def remove(device, index, fields, kind)
    var bad = self.bad_id(fields, 0, false)
    if bad != nil   return bad    end
    var id = fields[0]
    var r = self.record(index)
    for e : r[3]
      if e[kind == 1 ? 3 : 4] == id   return 0xCB   end     # InvalidInState
    end
    var position = self.ids(r, kind).find(id)
    if position == nil    return 0x8B   end
    var kept = self.copy(r[kind])
    kept.remove(position)
    var changed = {1: r[1], 2: r[2], 3: r[3]}
    changed[kind] = kept
    if !self.save(index, changed)   return 1    end
    matter.store_remove((kind == 1 ? "root" : "client") + str(id))
    self.reports(device, kind == 1 ? 1 : 3)
    return 0
  end

  # A new key pair, or the request again for one that exists
  def client_csr(device, index, fields)
    import crypto
    var nonce = fields.find(0)
    if !isinstance(nonce, bytes)    return 0x85   end
    if size(nonce) != 32    return 0x87   end
    var bad = self.bad_id(fields, 1, true)
    if bad != nil   return bad    end
    var r = self.record(index)
    var id = fields[1]
    var client
    if id == nil
      if size(r[2]) >= self.MAX_CLIENTS   return 0x89   end
      client = {0: self.new_id(2), 1: crypto.random(32), 2: false}
      if !self.save(index, {1: r[1], 2: r[2] + [client], 3: r[3]})    return 1    end
      self.reports(device, 3)
    else
      client = self.entry(r[2], id)
      if client == nil    return 0x8B   end
    end
    var w = matter.Tlv().st(1)
    w.uint(0, client[0])
    w.bin(1, matter.OperationalCredentials.csr(client[1]))
    w.bin(2, crypto.EC_P256().ecdsa_sign_sha256(client[1], nonce))
    return [8, w.close()]
  end

  def provision_client(device, index, fields)
    import crypto
    var bad = self.bad_id(fields, 0, false)
    if bad != nil   return bad    end
    var certificate = fields.find(1)
    var intermediates = fields.find(2)
    if !isinstance(certificate, bytes) || !isinstance(intermediates, list)    return 0x85   end
    if size(certificate) > self.MAX_CERTIFICATE   return 0x87   end
    var key = matter.x509_key(certificate)
    if key == nil   return 0xCF   end
    if size(intermediates) > self.MAX_INTERMEDIATES   return 0x87   end
    for c : intermediates
      if !isinstance(c, bytes)    return 0x85   end
      if size(c) > self.MAX_CERTIFICATE   return 0x87   end
      if matter.x509_key(c) == nil    return 0xCF   end
    end
    var r = self.record(index)
    if self.id_of(r, 2, certificate) != nil   return 0xD0   end
    var client = self.entry(r[2], fields[0])
    if client == nil    return 0x8B   end
    if key != crypto.EC_P256().public_key(client[1])    return 0xCF   end
    var w = matter.Tlv().st(nil)
    w.bin(1, certificate)
    w.arr(2)
    for c : intermediates   w.bin(nil, c)   end
    w.close()
    w.close()
    if size(w.b) > self.MAX_CHAIN   return 0x89   end
    if !matter.store_save("client" + str(client[0]), w.b)   return 1    end
    if !client[2]
      client[2] = true
      if !self.save(index, r)
        client[2] = false
        matter.store_remove("client" + str(client[0]))
        return 1
      end
    end
    self.reports(device, 3)
    return 0
  end
end

class Matter_TlsClient : Matter_Cluster
  static var CLUSTER = 0x0802
  static var INVOKE_PRIVILEGE = 5
  static var ATTRIBUTES = [0, 1]
  static var ACCEPTED = [0, 2, 4]
  static var GENERATED = [1, 3]
  static var MAX_PROVISIONED = 5      # per fabric, the least the specification allows

  var store                           # the TLS Certificate Management cluster

  def init(endpoint, store)
    super(self).init(endpoint)
    self.store = store
  end

  def invoke_privilege(command)
    return command == 2 ? 3 : self.INVOKE_PRIVILEGE
  end

  # Nothing uses an endpoint yet, so its reference count is 0
  static def write_endpoint(w, t, e, index)
    w.st(t)
    w.uint(0, e[0])
    w.bin(1, e[1])
    w.uint(2, e[2])
    w.uint(3, e[3])
    if e[4] != nil    w.uint(4, e[4])   else w.null(4)    end
    w.uint(5, 0)
    w.uint(0xFE, index)
    w.close()
  end

  def read(device, session, attr, w, t)
    if attr == 0      w.uint(t, self.MAX_PROVISIONED)
    elif attr == 1
      w.arr(t)
      if session.fabric != nil
        var index = session.fabric.index
        for e : self.store.record(index)[3]   self.write_endpoint(w, nil, e, index)    end
      end
      w.close()
    else
      return false
    end
    return true
  end

  def invoke(device, session, command, fields, exchange)
    if self.ACCEPTED.find(command) == nil   return 0x81   end
    var status = self.store.refused(session, fields)
    if status != nil    return status   end
    if command == 0   return self.provision(device, session, fields, exchange)    end
    var index = session.fabric.index
    var bad = self.store.bad_id(fields, 0, false)
    if bad != nil   return bad    end
    var r = self.store.record(index)
    var e = self.store.entry(r[3], fields[0])
    if e == nil   return 0x8B   end
    if command == 2
      var w = matter.Tlv().st(1)
      self.write_endpoint(w, 0, e, index)
      return [3, w.close()]
    end
    var kept = self.store.copy(r[3])
    kept.remove(kept.find(e))
    if !self.store.save(index, {1: r[1], 2: r[2], 3: kept})   return 1    end
    device.changed(self.endpoint.id, self.CLUSTER, 1)
    return 0
  end

  def provision(device, session, fields, exchange)
    var index = session.fabric.index
    var host = fields.find(0)
    var port = fields.find(1)
    if !isinstance(host, bytes) || type(port) != 'int'    return 0x85   end
    if size(host) < 4 || size(host) > 253 || port < 1 || port > 65535   return 0x87   end
    for tag : 2 .. 4
      var bad = self.store.bad_id(fields, tag, tag != 2)
      if bad != nil   return bad    end
    end
    var r = self.store.record(index)
    var code
    if matter.time()[0] == nil    code = 6                                  # InvalidTime
    elif r[1].find(fields[2]) == nil    code = 3                            # RootCertificateNotFound
    elif fields[3] != nil
      var client = self.store.entry(r[2], fields[3])
      if client == nil || !client[2]    code = 4    end                     # ClientCertificateNotFound
    end
    var id = fields[4]
    if code == nil
      for e : r[3]
        if e[1] == host && e[2] == port && e[0] != id   code = 2    end     # EndpointAlreadyInstalled
      end
    end
    if code != nil    return device.cluster_failure(session, exchange, self.CLUSTER, 0, code)   end
    var kept = self.store.copy(r[3])
    if id == nil
      if size(kept) >= self.MAX_PROVISIONED   return 0x89   end
      id = self.store.new_id(3)
      kept.push(nil)
    else
      if self.store.entry(kept, id) == nil    return 0x8B   end
    end
    var e = {0: id, 1: host, 2: port, 3: fields[2], 4: fields[3]}
    for i : 0 .. size(kept) - 1
      if kept[i] == nil || kept[i][0] == id   kept[i] = e   end
    end
    if !self.store.save(index, {1: r[1], 2: r[2], 3: kept})   return 1    end
    device.changed(self.endpoint.id, self.CLUSTER, 1)
    return [1, matter.Tlv().st(1).uint(0, id).close()]
  end
end
