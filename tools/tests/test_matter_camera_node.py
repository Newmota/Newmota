"""The clusters of a Matter camera node, run on the host.

The real Berry classes, from the Interaction Model down, run in the Berry Python port. Only the
native matter module and crypto are stand-ins. Values and expected answers follow connectedhomeip's
TC_TIMESYNC_2_4 to 2_13, TC_TLSCERT and TC_TLSCLIENT tests. The camera data are the BK7258's.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from newmota.model import ROOT

BERRY_ROOT = ROOT / "src/third_party/berry"
EMBEDDED = ROOT / "src/app/services/matter/berry/embedded"
CLASSES = ("base38", "tlv", "im", "model", "device", "client", "time", "tls", "node", "camera")

# Keys and digests only have to differ and to be the same each time.
CRYPTO = """
var crypto = module("crypto")
var counter = 0
def mix(b, salt)
  var out = bytes(-32)
  for i : 0 .. 31 out[i] = salt + i end
  var i = 0
  while i < size(b)
    out[i % 32] = (out[i % 32] * 31 + b[i] + i) & 0xFF
    i += i < 96 ? 1 : size(b) / 512 + 1
  end
  return out
end
crypto.random = def (n)
  counter += 1
  var out = bytes(-n)
  for i : 0 .. n - 1 out[i] = (counter * 7 + i * 13) & 0xFF end
  return out
end
class SHA256
  var b
  def init() self.b = bytes() end
  def update(v) self.b .. v return self end
  def out() return mix(self.b, 1) end
end
class EC_P256
  def public_key(k) return bytes("04") + mix(k, 2) + mix(k, 3) end
  def ecdsa_sign_sha256(k, d) return mix(k + d, 4) + mix(k + d, 5) end
  def ecdsa_sign_sha256_asn1(k, d) return bytes("3044") + mix(k + d, 4) + mix(k + d, 5) end
end
crypto.SHA256 = SHA256
crypto.EC_P256 = EC_P256
return crypto
"""

NEWMOTA = """
var newmota = module("newmota")
newmota.cmd = def (c) return c == "Status 5" ? {'StatusNET': {'Mac': "02:00:00:00:00:01"}} : nil end
newmota.now = 1000
newmota.millis = def () return newmota.now end
return newmota
"""

# The BK7258 with a GC2145 at 640x480
CAM = """
var cam = module("cam")
cam.state = {'width': 640, 'height': 480, 'fps': 20, 'session': 1}
cam.image = bytes("FFD8FFD9")
cam.offers = []
cam.info = def () return cam.state end
cam.get_image = def () return cam.image end
cam.media = 0
cam.webrtc_answer = def (sdp)
  cam.offers.push(sdp)
  cam.media += 1
  return ["v=0 answer", cam.media]
end
cam.webrtc_session = def () return cam.media end
cam.webrtc_close = def (id) if id == cam.media cam.media = 0 end end
return cam
"""

RUNNER = """
import global
import string
import sys
sys.path().push(_argv[1])
import crypto
import newmota

global.log = def (m, l) end

# The native module: a TLV reader, a store, a clock and a session of either transport
def value(b, at, width, signed)
  if width == 8 return b[at .. at + 7] end
  return signed ? b.geti(at, width) : b.get(at, width)
end
def element(b, at)              # Gives [tag, value, next], with the end marker as tag -1
  var kind = b[at] & 0x1F
  var tag = nil
  at += 1
  if b[at - 1] & 0xE0 tag = b[at] at += 1 end
  if kind < 8
    var width = 1 << (kind & 3)
    return [tag, value(b, at, width, kind < 4), at + width]
  elif kind < 10 return [tag, kind == 9, at]
  elif kind >= 0x0C && kind < 0x14
    var width = 1 << (kind & 3)
    var n = b.get(at, width)
    var data = n > 0 ? b[at + width .. at + width + n - 1] : bytes()
    return [tag, kind < 0x10 ? data.asstring() : data, at + width + n]
  elif kind == 0x14 return [tag, nil, at]
  elif kind == 0x18 return [-1, nil, at]
  end
  var list_ = kind == 0x16
  var out = list_ ? [] : {}
  while true
    var e = element(b, at)
    at = e[2]
    if e[0] == -1 return [tag, out, at] end
    if list_ out.push(e[1]) else out[e[0]] = e[1] end
  end
end
def epoch(seconds)              # Matter seconds as an epoch-us
  var out = bytes(-8)
  var carry = 0
  for i : 0 .. 7
    var v = (i < 4 ? ((seconds >> (i * 8)) & 0xFF) * 1000000 : 0) + carry
    out[i] = v & 0xFF
    carry = v >> 8
  end
  return out
end
def seconds_of(us)              # The inverse, for whole seconds
  var out = 0
  for i : 0 .. 30
    var next = out | (1 << (30 - i))
    if epoch(next).reverse().tohex() <= us.copy().reverse().tohex() out = next end
  end
  return out
end

var files = {}
var clock = nil, source = 0
var hold = nil                  # [known, seconds, daylight] under Matter
var own = [3600, 7200]
var ntp = nil
var transport = 2
var sent = []
var fail_saves = 0
var matter = module("matter")
matter.tlv = def (b) return element(b, 0)[1] end
matter.now = def () return newmota.now end
matter.systime = def () return bytes(-8) end
matter.store_load = def (n) return files.find(n) end
matter.store_save = def (n, b)
  if fail_saves == 1 fail_saves = 0 return false end
  if fail_saves > 1 fail_saves -= 1 end
  files[n] = b.copy()
  return true
end
matter.store_remove = def (n) if files.contains(n) files.remove(n) end return true end
matter.transport = def (ctx) return transport end
matter.max_message = def (ctx) return transport == 2 ? 32000 : 1232 end
matter.send = def (ctx, exchange, initiator, protocol, opcode, b, reliable)
  sent.push([opcode, b.copy(), exchange])
  return true
end
matter.session_export = def (ctx) return nil end
matter.time = def () return [clock != nil ? epoch(clock) : nil, clock != nil ? source : 0] end
matter.time_set = def (us)
  if source == 1 || source == 2 || source == 4 return false end
  clock = seconds_of(us)
  source = 5
  return true
end
matter.time_shift = def (us, s) return epoch(seconds_of(us) + s) end
matter.zone = def () return [hold != nil, own[0], hold != nil && hold[0] ? hold[1] : own[1]] end
matter.zone_hold = def (s, daylight) hold = [s != nil, s, daylight] end
matter.zone_release = def () hold = nil end
matter.ntp_server = def (s)
  if s == "RandomString" return false end
  ntp = s
  return true
end
# A certificate here is its marker, its public key and filling
matter.x509_key = def (der) return size(der) > 65 && der[0] == 0x30 ? der[1 .. 65] : nil end
matter.build_passcode = def () return 20202021 end
matter.build_discriminator = def () return 3840 end
matter.tcp_supported = def () return true end
matter.wifi_connected = def () return true end
matter.ble_supported = def () return false end
matter.output_revision = def () return 0 end
matter.sensor_revision = def () return 0 end
matter.sessions_dirty = def () return 0 end
for name : ["mdns_host", "mdns_clear", "mdns_add", "mdns_commit", "ble_stop", "fabric_remove"]
  matter.(name) = def () end
end
for name : ["Bridge", "WindowCovering", "ElectricalPower"] matter.(name) = nil end
global.matter = matter
for name : string.split(_argv[2], ",")
  var f = open(_argv[3] + "/matter_" + name + ".be")
  compile(f.read())()
  f.close()
end
for name : ["Base38", "Tlv", "Report", "Subscription", "IM", "Cluster", "Descriptor", "AccessControl",
            "BasicInformation", "GeneralCommissioning", "NetworkCommissioning",
            "GeneralDiagnostics", "AdminCommissioning", "OperationalCredentials", "GroupKeys",
            "Identify", "Groups", "OnOff", "VirtualOutput", "Fabric", "Session", "Endpoint",
            "Device", "Client", "NodeClient", "PowerSource", "TimeSync", "TlsCertificates", "TlsClient",
            "CameraPTZ", "WebRTCProvider"]
  matter.(name) = global.("Matter_" + name)
end
class Cameras
  static def add_to(device) device.add_endpoint(0x0142, 1) end
end
matter.CameraStreams = Cameras
files["identity"] = matter.Tlv().st(nil).uint(1, 3840).uint(2, 20202021).bin(3, bytes(-16))
  .bin(4, bytes(-32)).bin(5, bytes(-65)).close().b

def fabric(index)
  var f = matter.Fabric()
  f.index = index
  f.rcac = bytes("1518") f.noc = bytes("1518") f.ipk = bytes(-16) f.vendor = 0xFFF1
  f.key = bytes(-32) f.label = "" f.fabric_id = bytes(-8) f.node_id = bytes(-8)
  f.compressed = bytes(-8)
  f.acl = [{1: 5, 2: 2, 3: nil, 4: nil}]
  return f
end
for i : 1 .. 2 files["fabric" + str(i)] = fabric(i).encode() end

var node
def start()
  node = global.Matter_CameraNode()
  for i : 0 .. size(node.fabrics) - 1
    var s = matter.Session(i, bytes(-16), node.fabrics[i])
    s.peer_node = bytes("0" + str(i + 1) + "00000000000000")
    s.cats = []
    node.sessions[i] = s
  end
end
start()

var failures = 0
var secret                      # The private key of the first client certificate
def same(a, b)                  # Berry compares maps by identity
  if isinstance(a, map) && isinstance(b, map)
    if size(a) != size(b) return false end
    for k : a.keys() if !b.contains(k) || !same(a[k], b[k]) return false end end
    return true
  elif isinstance(a, list) && isinstance(b, list)
    if size(a) != size(b) return false end
    for i : 0 .. size(a) - 1 if !same(a[i], b[i]) return false end end
    return true
  end
  return a == b
end
def check(name, got, want)
  if same(got, want) return end
  failures += 1
  print("FAILED " + name + ": got " + str(got) + ", want " + str(want))
end
def T() return matter.Tlv().st(1) end
var target = 0                  # The endpoint of invoke() and read()
# Invokes as fabric ctx + 1. Gives a status, ["cluster", status] or the
# response fields with the response command under "command".
def invoke(cluster, command, fields, ctx)
  ctx = ctx != nil ? ctx : 0
  var w = matter.Tlv().st(nil).bool(0, false).bool(1, false).arr(2).st(nil)
  w.lst(0).uint(0, target).uint(1, cluster).uint(2, command).close()
  w.raw(fields.close().b).close().close().uint(0xFF, 13).close()
  sent = []
  node.message(ctx, 7, true, 1, 8, w.b)
  check("one answer", size(sent), 1)
  check("answer fits", size(sent[0][1]) <= matter.max_message(ctx), true)
  var r = matter.tlv(sent[0][1])[1][0]
  if r.contains(0)
    var out = r[0][1]
    out["command"] = r[0][0][2]
    return out
  end
  check("status path", [r[1][0][1], r[1][0][2]], [cluster, command])
  var status = r[1][1]
  return status.contains(1) ? ["cluster", status[1]] : status[0]
end
def read(cluster, attribute, ctx)
  ctx = ctx != nil ? ctx : 0
  var w = matter.Tlv().st(nil).arr(0)
  matter.Report.path(w, nil, target, cluster, attribute)
  w.close().bool(3, ctx < 0).uint(0xFF, 13).close()
  sent = []
  node.message(ctx, 7, true, 1, 2, w.b)
  var r = matter.tlv(sent[0][1])[1][0]
  return r.contains(1) ? r[1][2] : "status " + str(r[0][1][0])
end
# The TimeSync events since the last call, as [id, first field]
def events()
  var out = []
  for e : node.events
    if e['cluster'] == 0x38 out.push([e['id'], matter.tlv(e['data']).find(0)]) end
  end
  node.events = []
  return out
end
def pass(seconds)
  newmota.now += seconds * 1000
  if clock != nil clock += seconds end
  node.time.poll(node)
end
def zones(list_)
  var w = T().arr(0)
  for z : list_
    w.st(nil).int(0, z[0]).uint(1, z[1])
    if size(z) > 2 w.str(2, z[2]) end
    w.close()
  end
  return w.close()
end
def dst(list_)
  var w = T().arr(0)
  for d : list_
    w.st(nil).int(0, d[0]).u64(1, epoch(d[1]))
    if d[2] == nil w.null(2) else w.u64(2, epoch(d[2])) end
    w.close()
  end
  return w.close()
end
var long_name = "0123456789012345678901234567890123456789012345678901234567890123"
def certificate(key, n)
  var c = bytes("30") + key
  c.resize(n)
  c[n - 1] = 0x5A
  return c
end
def key_of(i) return crypto.EC_P256().public_key(bytes().add(i, 4)) end
def root(i, n) return certificate(key_of(i), n) end
def provision(id, c, chain)
  var w = T().uint(0, id).bin(1, c).arr(2)
  for i : chain w.bin(nil, i) end
  return w.close()
end
var host = bytes().fromstring("example.com")
def endpoint(h, port, ca, cc, id)
  var w = T().bin(0, h).uint(1, port).uint(2, ca)
  if cc != nil w.uint(3, cc) else w.null(3) end
  if id != nil w.uint(4, id) else w.null(4) end
  return w
end

# The root endpoint
def test_root()
  var servers = read(0x1D, 1)
  for id : [0x2F, 0x38, 0x801, 0x802] check("server " + str(id), servers.find(id) != nil, true) end
  check("device types", read(0x1D, 0), [{0: 0x16, 1: node.endpoints[0].device_types[0][1]}, {0: 0x11, 1: 1}])
  check("power source", [read(0x2F, 0), read(0x2F, 1), read(0x2F, 2), read(0x2F, 5), read(0x2F, 0x1F)],
    [1, 0, "DC supply", 1, [0, 1]])
  check("wired", [read(0x2F, 0xFFFC), read(0x2F, 0xFFFD)], [1, 3])
  check("clients", read(0x1D, 2), [0x38])
  check("features", [read(0x38, 0xFFFC), read(0x801, 0xFFFC), read(0x802, 0xFFFC)], [0x0B, 0, 0])
end
test_root()

# UTC
def test_utc()
  check("no time", [read(0x38, 0), read(0x38, 1), read(0x38, 2), read(0x38, 7)], [nil, 0, 0, nil])
  check("no granularity", invoke(0x38, 0, T().u64(0, epoch(1000)).uint(1, 0)), ["cluster", 2])
  check("bad granularity", invoke(0x38, 0, T().u64(0, epoch(1000)).uint(1, 5)), 0x85)
  check("set time", invoke(0x38, 0, T().u64(0, epoch(1000)).uint(1, 3)), 0)
  check("time", [read(0x38, 0), read(0x38, 1), read(0x38, 2)], [epoch(1000), 2, 2])
  check("less exact", invoke(0x38, 0, T().u64(0, epoch(2000)).uint(1, 1)), ["cluster", 2])
  source = 2
  check("NTP wins", invoke(0x38, 0, T().u64(0, epoch(2000)).uint(1, 4)), ["cluster", 2])
  check("NTP time", [clock, read(0x38, 1), read(0x38, 2)], [1000, 2, 4])
end
test_utc()

# The device's own zone, 1 h with 1 h of daylight time
def test_zone()
  check("own zone", read(0x38, 5), [{0: 3600, 1: 0}])
  check("own DST", read(0x38, 6), [{0: 3600, 1: epoch(0), 2: nil}])
  check("own local time", read(0x38, 7), epoch(8200))
  pass(0)
  events()

  check("zone not from 0", invoke(0x38, 2, zones([[3600, 1]])), 0x87)
  check("zone offset low", invoke(0x38, 2, zones([[-43201, 0]])), 0x87)
  check("zone offset high", invoke(0x38, 2, zones([[50401, 0]])), 0x87)
  check("zone name", invoke(0x38, 2, zones([[0, 0, long_name + "x"]])), 0x87)
  check("two zones", invoke(0x38, 2, zones([[0, 0], [3600, 1]])), 0x89)
  check("refused zones change nothing", [hold, events()], [nil, []])
  check("set zone", invoke(0x38, 2, zones([[7200, 0, "Test/City"]])), {0: true, "command": 3})
  check("zone", read(0x38, 5), [{0: 7200, 1: 0, 2: "Test/City"}])
  check("zone events", events(), [[2, 7200], [0, nil], [1, false]])
  check("no DST table", [read(0x38, 6), read(0x38, 7), hold[0]], [[], nil, false])

  check("DST unsorted", invoke(0x38, 4, dst([[3600, 200, nil], [0, 100, 200]])), 0x87)
  check("DST overlap", invoke(0x38, 4, dst([[3600, 0, 200], [0, 100, nil]])), 0x87)
  check("DST two open", invoke(0x38, 4, dst([[3600, 0, nil], [0, 100, nil]])), 0x87)
  check("DST ends early", invoke(0x38, 4, dst([[3600, 200, 100]])), 0x87)
  check("DST too many", invoke(0x38, 4,
    dst([[0, 0, 1], [0, 1, 2], [0, 2, 3], [0, 3, 4], [0, 4, 5]])), 0x89)
  check("refused DST changes nothing", read(0x38, 6), [])
  check("set DST", invoke(0x38, 4, dst([[3600, 0, 1010], [1800, 1020, 1030]])), 0)
  check("DST", read(0x38, 6), [{0: 3600, 1: epoch(0), 2: epoch(1010)}, {0: 1800, 1: epoch(1020), 2: epoch(1030)}])
  check("local time", [read(0x38, 7), hold], [epoch(1000 + 7200 + 3600), [true, 10800, true]])
  check("DST active", events(), [[1, true]])
  pass(12)
  check("between entries", [read(0x38, 7), events()], [epoch(1012 + 7200), [[1, false]]])
  pass(10)
  check("second entry", [read(0x38, 7), events()], [epoch(1022 + 7200 + 1800), [[1, true]]])
  var saved = files["time"]
  pass(10)
  check("all expired", [read(0x38, 6), read(0x38, 7), events()], [[], nil, [[0, nil], [1, false]]])
  check("own settings meanwhile", hold[0], false)
  check("expiry writes no flash", files["time"], saved)

  # A restart keeps the zone; a Timezone command afterwards takes it back
  start()
  events()
  pass(0)
  check("stored zone", read(0x38, 5), [{0: 7200, 1: 0, 2: "Test/City"}])
  hold = nil
  pass(1)
  check("Timezone command", [read(0x38, 5), hold], [[{0: 3600, 1: 0}], nil])
  check("DST for the own zone", [invoke(0x38, 4, dst([[0, 0, nil]])), read(0x38, 5), hold],
    [0, [{0: 3600, 1: 0}], [true, 3600, false]])
  invoke(0x38, 2, zones([]))
  check("empty zone list", [read(0x38, 5), hold], [[{0: 3600, 1: 0}], nil])
end
test_zone()

# DefaultNTP
def test_sources()
  check("bad NTP name", invoke(0x38, 5, T().str(0, "RandomString")), 0x85)
  check("long NTP name", invoke(0x38, 5, T().str(0, long_name + long_name + ".")), 0x87)
  check("NTP name", [invoke(0x38, 5, T().str(0, "time.nist.gov")), read(0x38, 4), ntp],
    [0, "time.nist.gov", "time.nist.gov"])
  ntp = nil
  start()
  check("stored NTP name", ntp, "time.nist.gov")
  check("no NTP name", [invoke(0x38, 5, T().null(0)), read(0x38, 4), ntp], [0, nil, nil])

  # Trusted time source
  events()
  check("trusted null", [invoke(0x38, 1, T().null(0)), events()], [0, [[4, nil]]])
  check("trusted", invoke(0x38, 1, T().st(0).u64(0, bytes("0200000000000000")).uint(1, 0).close(), 1), 0)
  check("trusted read", read(0x38, 3), {0: 2, 1: bytes("0200000000000000"), 2: 0})
  source = 0
  clock = nil
  sent = []
  pass(0)
  check("asks the source", [size(sent), sent[0][0]], [1, 2])
  var answer = matter.Tlv().st(nil).arr(1)
  for a : [[0, epoch(5000)], [1, 3]]
    answer.st(nil).st(1).uint(0, 1)
    matter.Report.path(answer, 1, 0, 0x38, a[0])
    if a[0] == 0 answer.u64(2, a[1]) else answer.uint(2, a[1]) end
    answer.close().close()
  end
  node.message(1, sent[0][2], false, 1, 5, answer.close().bool(4, true).close().b)
  check("time from the source", [clock, read(0x38, 1), read(0x38, 2)], [5000, 2, 3])
  source = 0
  clock = nil
  pass(400)
  check("time failure", events().find([3, nil]) != nil, true)
  source = 2
  clock = 6000
end
test_sources()

# TLS certificates
def test_roots()
  check("no roots", [read(0x801, 1), invoke(0x801, 2, T().null(0))], [[], 0x8B])
  check("root too long", invoke(0x801, 0, T().bin(0, root(1, 3001)).null(1)), 0x87)
  check("root not X.509", invoke(0x801, 0, T().bin(0, bytes("0102")).null(1)), 0xCF)
  check("root id range", invoke(0x801, 0, T().bin(0, root(1, 100)).uint(1, 0xFFFF)), 0x87)
  check("root id unknown", invoke(0x801, 0, T().bin(0, root(1, 100)).uint(1, 4)), 0x8B)
  for i : 0 .. 4
    check("root", invoke(0x801, 0, T().bin(0, root(i, 3000)).null(1)), {0: i, "command": 1})
  end
  check("roots full", invoke(0x801, 0, T().bin(0, root(9, 100)).null(1)), 0x89)
  check("root exists", invoke(0x801, 0, T().bin(0, root(2, 3000)).null(1)), 0xD0)
  check("root replaced", invoke(0x801, 0, T().bin(0, root(9, 100)).uint(1, 2)), {0: 2, "command": 1})
  check("all roots", size(invoke(0x801, 2, T().null(0))[0]), 5)
  check("one root", invoke(0x801, 2, T().uint(0, 2)), {0: [{0: 2, 1: root(9, 100), 0xFE: 1}], "command": 3})
  check("root by fingerprint", invoke(0x801, 4, T().bin(0, crypto.SHA256().update(root(3, 3000)).out())),
    {0: 3, "command": 5})
  check("fingerprint too long", invoke(0x801, 4, T().bin(0, bytes(-65))), 0x87)
  check("fingerprint unknown", invoke(0x801, 4, T().bin(0, bytes(-32))), 0x8B)
  check("other fabric", [read(0x801, 1, 1), invoke(0x801, 2, T().uint(0, 2), 1),
    invoke(0x801, 6, T().uint(0, 2), 1)], [[], 0x8B, 0x8B])
  check("ids across fabrics", invoke(0x801, 0, T().bin(0, root(2, 100)).null(1), 1), {0: 5, "command": 1})
  transport = 0
  check("commands need TCP", [invoke(0x801, 2, T().null(0)), invoke(0x802, 2, T().uint(0, 0))], [0xD1, 0xD1])
  check("ids over UDP", read(0x801, 1)[1], {0: 1, 0xFE: 1})
  transport = 2
  fail_saves = 2
  check("failed save", [invoke(0x801, 0, T().bin(0, root(8, 100)).null(1), 1), size(read(0x801, 1, 1))], [1, 1])
end
test_roots()

# TLS client certificates
def test_clients()
  check("short nonce", invoke(0x801, 7, T().bin(0, bytes(-31)).null(1)), 0x87)
  check("unknown client", invoke(0x801, 7, T().bin(0, bytes(-32)).uint(1, 3)), 0x8B)
  var request = invoke(0x801, 7, T().bin(0, bytes(-32)).null(1))
  secret = matter.tlv(files["tls1"])[2][0][1]
  var public = crypto.EC_P256().public_key(secret)
  check("request", [request[0], request["command"], size(request[2])], [0, 8, 64])
  check("request names the key", string.find(request[1].tohex(), public.tohex()) > 0, true)
  check("same key again", invoke(0x801, 7, T().bin(0, bytes(-32)).uint(1, 0)), request)
  check("before a certificate", read(0x801, 3), [{0: 0, 1: nil, 2: [], 0xFE: 1}])
  var client = certificate(public, 3000)
  var chain = []
  for i : 0 .. 8 chain.push(root(20 + i, 3000)) end
  check("client key", invoke(0x801, 9, provision(0, root(1, 100), [])), 0xCF)
  check("client unknown", invoke(0x801, 9, provision(7, client, [])), 0x8B)
  check("client chain invalid", invoke(0x801, 9, provision(0, client, [bytes("00")])), 0xCF)
  check("client", invoke(0x801, 9, provision(0, client, chain)), 0)
  check("client again", invoke(0x801, 9, provision(0, client, [])), 0xD0)
  check("client read", invoke(0x801, 0x0A, T().uint(0, 0)),
    {0: [{0: 0, 1: client, 2: chain, 0xFE: 1}], "command": 0x0B})
  check("client by fingerprint", invoke(0x801, 0x0C, T().bin(0, crypto.SHA256().update(client).out())),
    {0: 0, "command": 0x0D})
  invoke(0x801, 7, T().bin(0, bytes(-32)).null(1))
  check("clients full", invoke(0x801, 7, T().bin(0, bytes(-32)).null(1)), 0x89)
end
test_clients()

# TLS endpoints
def test_endpoints()
  check("short host", invoke(0x802, 0, endpoint(bytes("616263"), 443, 1)), 0x87)
  check("long host", invoke(0x802, 0, endpoint(bytes(-254), 443, 1)), 0x87)
  check("port", invoke(0x802, 0, endpoint(host, 0, 1)), 0x87)
  check("root missing", invoke(0x802, 0, endpoint(host, 443, 9)), ["cluster", 3])
  check("root of another fabric", invoke(0x802, 0, endpoint(host, 443, 5)), ["cluster", 3])
  check("client missing", invoke(0x802, 0, endpoint(host, 443, 1, 9)), ["cluster", 4])
  check("client without certificate", invoke(0x802, 0, endpoint(host, 443, 1, 1)), ["cluster", 4])
  check("endpoint", invoke(0x802, 0, endpoint(host, 443, 1, 0)), {0: 0, "command": 1})
  check("endpoint exists", invoke(0x802, 0, endpoint(host, 443, 1)), ["cluster", 2])
  check("endpoint unknown", invoke(0x802, 0, endpoint(host, 444, 1, nil, 9)), 0x8B)
  for i : 1 .. 4 check("endpoints", invoke(0x802, 0, endpoint(host, 443 + i, 2))[0], i) end
  check("endpoints full", invoke(0x802, 0, endpoint(host, 500, 1)), 0x89)
  check("endpoint changed", invoke(0x802, 0, endpoint(host, 443, 3, 0, 0)), {0: 0, "command": 1})
  var expected = {0: 0, 1: host, 2: 443, 3: 3, 4: 0, 5: 0, 0xFE: 1}
  check("endpoint found", invoke(0x802, 2, T().uint(0, 0)), {0: expected, "command": 3})
  check("endpoints read", [size(read(0x802, 1)), read(0x802, 1)[0], read(0x802, 1, 1)], [5, expected, []])
  check("in use", [invoke(0x801, 6, T().uint(0, 3)), invoke(0x801, 0x0E, T().uint(0, 0))], [0xCB, 0xCB])
  check("endpoint removed", [invoke(0x802, 4, T().uint(0, 0)), invoke(0x802, 4, T().uint(0, 0))], [0, 0x8B])
  check("root removed", [invoke(0x801, 6, T().uint(0, 3)), files.contains("root3")], [0, false])
  clock = nil
  check("endpoint without time", invoke(0x802, 0, endpoint(host, 600, 1)), ["cluster", 6])
  clock = 6000
end
test_endpoints()

# No answer or attribute carries a private key
def test_lifetime()
  for m : [read(0x801, 3), invoke(0x801, 0x0A, T().uint(0, 0)), read(0x802, 1)]
    check("key stays inside", string.find(sent[0][1].tohex(), secret.tohex()), -1)
  end

  # Persistence and the end of a fabric
  start()
  check("stored", [size(read(0x801, 1)), size(read(0x801, 3)), size(read(0x802, 1)), size(read(0x801, 1, 1))],
    [4, 2, 4, 1])
  check("next id", invoke(0x801, 0, T().bin(0, root(30, 100)).null(1)), {0: 7, "command": 1})
  check("trusted kept", read(0x38, 3)[0], 2)
  events()
  node.remove_fabric(node.fabrics[1])
  check("trusted leaves", [read(0x38, 3), events()], [nil, [[4, nil]]])
  node.remove_fabric(node.fabrics[0])
  var left = []
  for name : files.keys()
    if string.find(name, "root") == 0 || string.find(name, "client") == 0 || name == "tls1" || name == "tls2"
      left.push(name)
    end
  end
  check("nothing left", left, [])

  # A fabric undone by the fail-safe, and one lost in a restart before it was complete
  var f = fabric(1)
  node.fabrics.push(f)
  node.pending = f
  node.sessions[0] = matter.Session(0, bytes(-16), f)
  invoke(0x801, 0, T().bin(0, root(1, 100)).null(1))
  node.sessions[1] = matter.Session(1, bytes(-16), nil)
  check("trusted over PASE", invoke(0x38, 1, T().st(0).u64(0, bytes(-8)).uint(1, 0).close(), 1), 0)
  check("while pending", [files.contains("tls1"), read(0x38, 3)[0]], [true, 1])
  node.failsafe_expired()
  check("after the fail-safe", [files.contains("tls1"), read(0x38, 3, 1)], [false, nil])
  check("PASE without a fabric", invoke(0x38, 1, T().null(0), 1), 0x7E)
  node.fabrics.push(f)
  invoke(0x801, 0, T().bin(0, root(1, 100)).null(1))
  start()
  check("after a restart", files.contains("tls1"), false)

  # Without a camera the root endpoint stays as it was
  matter.CameraStreams = nil
  start()
  check("no camera", [node.tls, node.find_cluster(0, 0x38), node.endpoints[0].clients], [nil, nil, nil])
end
test_lifetime()

# The Camera endpoint over the BK7258's encoder
def video(low, high, codec)
  var w = T().uint(0, 3).uint(1, codec).uint(2, 1).uint(3, 30)
  w.st(4).uint(0, low).uint(1, 240).close().st(5).uint(0, high).uint(1, 1080).close()
  return w.uint(6, 300000).uint(7, 2000000).uint(8, 4000)
end
def audio(codec, rate)
  return T().uint(0, 3).uint(1, codec).uint(2, 1).uint(3, rate).uint(4, 16000).uint(5, 16)
end
def snapshot() return T().uint(0, 0).uint(1, 1).st(2).uint(0, 320).uint(1, 240).close()
  .st(3).uint(0, 1920).uint(1, 1080).close().uint(4, 90) end
def test_camera()
  import cam
  matter.CameraStreams = global.Matter_CameraStreams
  files["fabric1"] = fabric(1).encode()
  start()
  target = node.endpoints[1].id
  var servers = read(0x1D, 1)
  check("camera servers", [servers.find(0x551) != nil, servers.find(0x552), servers.find(0x553) != nil],
    [true, nil, true])
  check("requestor", read(0x1D, 2), [0x554])
  check("features", read(0x551, 0xFFFC), 7)
  check("one encoder", [read(0x551, 0), read(0x551, 1)], [1, 640 * 480 * 20])
  check("sensor", read(0x551, 2), {0: 640, 1: 480, 2: 20})
  check("bit rates", [read(0x551, 5), read(0x551, 0x0B)], [[{0: 0, 1: {0: 640, 1: 480}, 2: 264000}], 4320000])
  check("microphone", read(0x551, 7), {0: 1, 1: [0], 2: [8000, 48000], 3: [16]})
  check("snapshots", read(0x551, 0x0A), [{0: {0: 640, 1: 480}, 1: 20, 2: 0, 3: true, 4: true}])
  check("frame rate", read(0x551, 0x0C), 20)
  check("viewport", read(0x551, 0x18), {0: 0, 1: 0, 2: 640, 3: 480})

  check("H.264", invoke(0x551, 3, video(320, 1920, 0)), {"command": 4, 0: 1})
  check("H.265", invoke(0x551, 3, video(320, 1920, 1)), 0x87)
  check("too large", invoke(0x551, 3, video(1280, 1920, 0)), 0x87)
  check("Opus", invoke(0x551, 0, audio(0, 48000)), {"command": 1, 0: 2})
  check("AAC", invoke(0x551, 0, audio(1, 48000)), 0x87)
  check("no snapshot stream", invoke(0x551, 0x0C, T().null(0)), 0xCB)
  check("snapshot stream", invoke(0x551, 7, snapshot()), {"command": 8, 0: 3})
  var captured = invoke(0x551, 0x0C, T().null(0))
  check("snapshot", [captured[0], captured[1], captured[2]], [cam.image, 0, {0: 640, 1: 480}])

  # The encoder has no JPEG while it makes H.264
  cam.image = nil
  check("JPEG fails", invoke(0x551, 0x0C, T().null(0)), 1)
  cam.state['session'] = 3
  check("snapshot during H.264", invoke(0x551, 0x0C, T().null(0)), 0xCB)

  var offer = T().null(0).str(1, "v=0 offer").uint(2, 3).uint(3, 1).null(4).null(5)
  invoke(0x553, 2, offer)
  var provider = node.find_cluster(target, 0x553)
  check("offer", [cam.offers, size(provider.sessions)], [["v=0 offer"], 1])

  # Each way a session ends takes it from CurrentSessions and stops its media
  provider.poll(node)
  check("session runs", size(read(0x553, 0)), 1)
  check("end", [invoke(0x553, 6, T().uint(0, provider.sessions[0]['id']).uint(1, 2)), read(0x553, 0), cam.media],
    [0, [], 0])
  invoke(0x553, 2, offer)
  cam.media += 1                  # A browser took over
  var media = cam.media
  provider.poll(node)
  var last = node.client.requests[-1]
  check("replaced", [last['command'], matter.tlv(last['fields'])[1], read(0x553, 0), cam.media], [3, 4, [], media])
  invoke(0x553, 2, offer)
  node.remove_fabric(node.fabrics[0])
  check("fabric removed", [provider.sessions, cam.media], [[], 0])
  var f = fabric(1)
  node.fabrics.push(f)
  node.pending = f
  node.sessions[0] = matter.Session(0, bytes(-16), f)
  invoke(0x553, 2, offer)
  check("session of a pending fabric", [size(provider.sessions), cam.media != 0], [1, true])
  node.failsafe_expired()
  check("fail-safe", [provider.sessions, cam.media], [[], 0])
end
test_camera()

print("failures", failures)
"""


class MatterCameraNodeTest(unittest.TestCase):
    maxDiff = None

    def test_clusters(self):
        with tempfile.TemporaryDirectory() as name:
            helpers = Path(name)
            (helpers / "crypto.be").write_text(CRYPTO)
            (helpers / "newmota.be").write_text(NEWMOTA)
            (helpers / "cam.be").write_text(CAM)
            (helpers / "runner.be").write_text(RUNNER)
            result = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "berry_port",
                    "-s",
                    "-g",
                    str(helpers / "runner.be"),
                    str(helpers),
                    ",".join(CLASSES),
                    str(EMBEDDED),
                ],
                cwd=BERRY_ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(result.stdout, "failures 0\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
