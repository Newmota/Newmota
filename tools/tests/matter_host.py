"""Runs the Matter node's Berry classes on the host.

The real classes, from the Interaction Model down, run in the Berry Python port. Only the native
matter module and crypto are stand-ins.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path

from newmota.model import ROOT

BERRY_ROOT = ROOT / "src/third_party/berry"
EMBEDDED = ROOT / "src/app/services/matter/berry/embedded"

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

PRELUDE = """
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
var items_left = 0
def element(b, at)              # Gives [tag, value, next], with the end marker as tag -1
  items_left -= 1
  if items_left < 0 raise "too_many" end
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
matter.tlv = def (b, limit)
  items_left = (limit != nil ? limit : 128) + 1
  try return element(b, 0)[1] except "too_many" return false end
end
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
for name : global()
  if string.find(name, "Matter_") == 0 matter.(name[7 .. ]) = global.(name) end
end
files["identity"] = matter.Tlv().st(nil).uint(1, 3840).uint(2, 20202021).bin(3, bytes(-16))
  .bin(4, bytes(-32)).bin(5, bytes(-65)).close().b

var failures = 0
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
"""


# A node with commissioners and controllers: crypto that only has to agree with itself, sessions of
# the native stack, and messages both ways.
NODE = """
matter.Client = nil
matter.CameraStreams = nil

# Crypto that only has to agree with itself
def mix(b, salt) return crypto.SHA256().update(b).update(bytes().add(salt, 1)).out() end
class HKDF_SHA256
  def derive(key, salt, info, n) return (mix(key + salt + info, 6) + mix(info + key + salt, 7))[0 .. n - 1] end
end
class SPAKE2P_Matter
  var pA, pB, cA, cB, Ke, L
  def init(w0, w1, L) self.L = L end
  def compute_pB(y) self.pB = bytes(-65) end
  def compute_ZV_verifier(pA) end
  def set_context(c) end
  def compute_TT_hash(m) self.cA = mix(self.L, 8) self.cB = mix(self.L, 9) self.Ke = bytes(-16) end
end
def ecdsa_sign(public, d) return mix(public + d, 4) + mix(public + d, 5) end
class EC_P256 : crypto.EC_P256
  def ecdsa_verify_sha256(public, d, signature) return signature == ecdsa_sign(public, d) end
end
class HMAC_SHA256 : crypto.SHA256
  def init(key) super(self).init() self.update(key) end
end
crypto.HKDF_SHA256 = HKDF_SHA256
crypto.HMAC_SHA256 = HMAC_SHA256
crypto.SPAKE2P_Matter = SPAKE2P_Matter
crypto.EC_P256 = EC_P256

def id(low) return matter.Fabric.id64(low) end
# Certificates: subject, public key and a signature over both
def public_of(k) return crypto.EC_P256().public_key(k) end
def cert_data(c)
  var v = matter.tlv(c)
  return v[9] + matter.Fabric.id64(v[6].find(17)) + matter.Fabric.id64(v[6].find(21))
end
def certificate(public, issuer, node_id, fabric_id, authority)
  var c
  for signature : 0 .. 1
    var w = matter.Tlv().st(nil).lst(6)
    if node_id != nil w.u64(17, id(node_id)) end
    if fabric_id != nil w.u64(21, id(fabric_id)) end
    w.close().bin(9, public).lst(10).st(1).bool(1, authority == true).close().close()
    w.bin(11, signature == 1 ? ecdsa_sign(issuer, cert_data(c)) : bytes())
    c = w.close().b
  end
  return c
end
matter.cert_tbs = cert_data
matter.cert_cats = def (c) return [] end

# Native sessions by context, and what happened in which order
var natives = {}
var journal = []
var generation = 0
var next_session = 100
var transport_ok = true
def add_native(fabric)
  for slot : 0 .. 15
    var taken = false
    for ctx : natives.keys() if ctx & 0xFF == slot taken = true end end
    if !taken
      generation += 1
      natives[(generation << 8) | slot] = fabric
      return (generation << 8) | slot
    end
  end
  return -1
end
matter.session = def (from, l, p, i2r, r2i, peer, own_node, fabric) return add_native(fabric) end
matter.session_remove = def (ctx) journal.push("remove " + str(ctx)) if natives.contains(ctx) natives.remove(ctx) end end
matter.fabric_remove = def (index)
  var gone = []
  for ctx : natives.keys() if natives[ctx] == index gone.push(ctx) end end
  for ctx : gone natives.remove(ctx) end
end
matter.session_export = def (ctx) return natives.contains(ctx) ? bytes().add(natives[ctx], 1) : nil end
matter.session_import = def (record) return add_native(record[0]) end
matter.session_saved = def (ctx) journal.push("saved " + str(ctx)) end
matter.new_session_id = def () next_session += 1 return next_session end
matter.max_message = def (ctx) return natives.contains(ctx) || ctx & 0xFF >= 16 ? 1232 : 0 end
matter.peer_active_interval = def (ctx, ms) end
matter.network_ready = def () return true end
matter.wifi_commit = def (ssid, password) journal.push("wifi") return true end
matter.ble_start = def () end
matter.ipv6_addresses = def () return [] end
newmota.wifi = def () return nil end
var store = matter.store_save
matter.store_save = def (name, b)
  var saved = store(name, b)
  journal.push((saved ? "save " : "failed ") + name)
  return saved
end
matter.send = def (ctx, exchange, initiator, protocol, opcode, b, reliable)
  if matter.max_message(ctx) == 0 return false end
  journal.push("send " + str(ctx))
  sent.push([opcode, b.copy(), exchange, ctx])
  return true
end

var node
var exchange = 0
def boot()
  natives = {}
  journal = []
  node = matter.Device()
end
def pass(seconds)
  newmota.now += seconds * 1000
  node.tick(newmota.now)
end
def message(ctx, protocol, opcode, w, on)
  if on == nil exchange += 1 end
  sent = []
  node.message(ctx, on != nil ? on : exchange, true, protocol, opcode, w)
  return size(sent) > 0 ? sent[-1] : nil
end
# Gives a status, the response fields, or nil without an answer
def invoke(ctx, cluster, command, fields, ep)
  var timed = cluster == 0x3C
  exchange += 1
  if timed message(ctx, 1, 0x0A, matter.Tlv().st(nil).uint(0, 5000).close().b, exchange) end
  var w = matter.Tlv().st(nil).bool(0, false).bool(1, timed).arr(2).st(nil)
  w.lst(0).uint(0, ep != nil ? ep : 0).uint(1, cluster).uint(2, command).close()
  w.raw((fields != nil ? fields : T()).close().b).close().close().uint(0xFF, 13).close()
  var answer = message(ctx, 1, 8, w.b, exchange)
  if answer == nil return nil end
  var r = matter.tlv(answer[1])[1][0]
  return r.contains(0) ? r[0][1] : r[1][1][0]
end
def read(ctx, cluster, attribute, ep)
  var w = matter.Tlv().st(nil).arr(0)
  matter.Report.path(w, nil, ep != nil ? ep : 0, cluster, attribute)
  var answer = message(ctx, 1, 2, w.close().bool(3, true).uint(0xFF, 13).close().b)
  if answer == nil return nil end
  var r = matter.tlv(answer[1])[1][0]
  return r.contains(1) ? r[1][2] : "status " + str(r[0][1][0])
end
def acl_entry(w, t, e)
  w.st(t).uint(1, e[1]).uint(2, e[2])
  if e[3] == nil w.null(3)
  else
    w.arr(3)
    for s : e[3] w.u64(nil, id(s)) end
    w.close()
  end
  if e[4] == nil w.null(4)
  else
    w.arr(4)
    for target : e[4]
      w.st(nil)
      for k : target.keys() w.uint(k, target[k]) end
      w.close()
    end
    w.close()
  end
  w.close()
end
# Writes an Access Control list, a list of entries or one entry to append, in one message of a write.
# Gives the statuses.
def write_acl(ctx, items, more, on)
  var w = matter.Tlv().st(nil).bool(0, false).bool(1, false).arr(2)
  for item : items
    w.st(nil).lst(1).uint(2, 0).uint(3, 0x1F).uint(4, 0)
    if isinstance(item, map) w.null(5) end
    w.close()
    if isinstance(item, map) acl_entry(w, 2, item)
    else
      w.arr(2)
      for e : item acl_entry(w, nil, e) end
      w.close()
    end
    w.close()
  end
  w.close().bool(3, more == true).uint(0xFF, 13).close()
  var answer = message(ctx, 1, 6, w.b, on)
  var out = []
  for r : matter.tlv(answer[1])[0] out.push(r[1][0]) end
  return out
end
def admin(node_id) return {1: 5, 2: 2, 3: [node_id], 4: nil} end
def viewer(node_id) return {1: 1, 2: 2, 3: [node_id], 4: nil} end
def acl_size(f) return size(f.acl) end
def stored_acl(index) return size(matter.tlv(matter.tlv(files["fabric" + str(index)])[12])) end

var root_key = bytes(-32)
root_key[0] = 9
var root = certificate(public_of(root_key), public_of(root_key), nil, nil)
def fabric(index, admin_id)
  var f = matter.Fabric()
  f.index = index
  f.rcac = root f.noc = bytes("1518") f.ipk = bytes(-16) f.vendor = 0xFFF1
  f.key = bytes(-32) f.label = "" f.fabric_id = id(index) f.node_id = id(50)
  f.compressed = crypto.HKDF_SHA256().derive(public_of(root_key)[1 .. ], f.fabric_id.copy().reverse(),
    bytes().fromstring("CompressedFabric"), 8)
  f.acl = [admin(admin_id)]
  return f
end
def case_session(f, peer, cats)
  var s = node.add_session(16, 1, 1, bytes(-16), bytes(-16), bytes(-16), id(peer), f.node_id, f)
  s.cats = cats != nil ? cats : []
  return s
end
def pase_end(slot, before)
  var h = node.handshakes.find(slot)
  var cA = h != nil ? h.cA : bytes(-32)
  var answer = message(slot, 0, 0x24, matter.Tlv().st(nil).bin(1, cA).close().b, 1)
  if answer[0] != 0x40 || answer[1].get(0, 2) != 0 return nil end
  for s : node.sessions if before.find(s.ctx) == nil return s.ctx end end
  return nil
end
# Runs a PASE handshake from an unsecured slot, up to a step. Gives the context of the session.
def pase(slot, steps)
  var before = []
  for s : node.sessions before.push(s.ctx) end
  var w = matter.Tlv().st(nil).bin(1, bytes(-32)).uint(2, 7).uint(3, 0).bool(4, false).close().b
  if message(slot, 0, 0x20, w, 1)[0] != 0x21 return nil end
  if steps == 1 return nil end
  message(slot, 0, 0x22, matter.Tlv().st(nil).bin(1, bytes(-65)).close().b, 1)
  if steps == 2 return nil end
  return pase_end(slot, before)
end
def add_noc(ctx, subject, fabric_id)
  var csr = invoke(ctx, 0x3E, 4, T().bin(0, bytes(-32)))
  if !isinstance(csr, map) return csr end
  var noc = certificate(public_of(node.pending_key), public_of(root_key), 60, fabric_id)
  var w = T().bin(0, noc).bin(2, bytes(-16))
  if subject != nil w.u64(3, subject) end
  return invoke(ctx, 0x3E, 6, w.uint(4, 0xFFF1))
end
def arm(ctx, seconds) return invoke(ctx, 0x30, 0, T().uint(0, seconds).uint(1, 5)) end
def code(answer) return isinstance(answer, map) ? answer[0] : answer end
"""


def run(classes: tuple[str, ...], script: str, **modules: str) -> subprocess.CompletedProcess[str]:
    """Runs a script after the prelude; it prints what failed and "failures 0" at its end."""
    with tempfile.TemporaryDirectory() as name:
        helpers = Path(name)
        for module, text in {"crypto": CRYPTO, "newmota": NEWMOTA, **modules}.items():
            (helpers / f"{module}.be").write_text(text)
        (helpers / "runner.be").write_text(PRELUDE + script + '\nprint("failures", failures)\n')
        return subprocess.run(
            [
                sys.executable,
                "-m",
                "berry_port",
                "-s",
                "-g",
                str(helpers / "runner.be"),
                str(helpers),
                ",".join(classes),
                str(EMBEDDED),
            ],
            cwd=BERRY_ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
