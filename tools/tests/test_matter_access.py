"""Commissioning, access control and restarts of the Matter node, run on the host.

The expected answers follow connectedhomeip: FailSafeContext, CommissioningWindowManager,
OperationalCredentialsCluster, AccessControl and WriteHandler. Certificates here have only the
fields the Berry classes read.
"""

from __future__ import annotations

import unittest

import matter_host

CLASSES = ("base38", "certs", "tlv", "secure", "im", "model", "device", "camera")

RUNNER = """
# A first commissioning: the answers of the commands, and the end of the PASE session (8, 16)
def test_commissioning()
  boot()
  var p = pase(16)
  check("PASE session", node.find_session(p) != nil, true)
  check("lives with a fail-safe", node.failsafe_deadline - newmota.now, 60000)
  check("second commissioner", pase(17), nil)
  check("arm", [code(arm(p, 60)), node.breadcrumb], [0, 5])
  check("no root", code(add_noc(p, id(1), 7)), 3)
  check("root", invoke(p, 0x3E, 0x0B, T().bin(0, root)), 0)
  check("second root", invoke(p, 0x3E, 0x0B, T().bin(0, root)), 0x87)
  check("no administrator", code(add_noc(p, nil, 7)), 6)
  check("NOC", code(add_noc(p, id(1), 7)), 0)
  check("no unrestricted entry", node.fabrics[0].acl[0][3], [id(1)])
  check("PASE has the fabric", read(p, 0x3E, 5), 1)
  check("one NOC", add_noc(p, id(1), 8), 0x87)
  check("network over PASE", code(invoke(p, 0x31, 2, T().bin(0, bytes("41")).bin(1, bytes("42")))), 0)
  check("complete over PASE", code(invoke(p, 0x30, 4)), 2)
  check("nothing stored", files.contains("fabric1"), false)
  var c = case_session(node.fabrics[0], 1).ctx
  check("arm over CASE", code(arm(c, 60)), 0)
  journal = []
  check("complete", code(invoke(c, 0x30, 4)), 0)
  check("stored", [files.contains("fabric1"), journal.find("wifi") != nil], [true, true])
  check("PASE session ended", [node.commissioning(), read(p, 0x28, 0), node.window], [false, nil, nil])
  check("its context is no handshake", message(p, 0, 0x20, bytes("1518")), nil)
  check("kept for repeats", natives.contains(p), true)
  pass(3)
  check("then removed", natives.contains(p), false)
  check("PASE session not stored", size(matter.tlv(files["sessions1"])[1]), 1)
  check("controller works", [read(c, 0x3E, 5), read(c, 0x3E, 3)], [1, 1])
end
test_commissioning()

# What ends a PASE session, and that the answer goes out first (8)
def test_pase_end()
  files.remove("fabric1")
  boot()
  var p = pase(16)
  check("disarm", code(arm(p, 0)), 0)
  check("ended by disarm", [node.commissioning(), read(p, 0x28, 0), natives.contains(p)], [false, nil, true])
  check("window stays", node.window != nil, true)
  p = pase(16)
  pass(61)
  check("ended by the fail-safe", [p != nil, node.commissioning(), read(p, 0x28, 0)], [true, false, nil])
  p = pase(16)
  message(p, 0, 0x40, bytes("0000000000000300"))
  check("closed by the peer", [node.commissioning(), node.failsafe_deadline], [false, nil])
  p = pase(16)
  node.command("MtrJoin", "0")
  check("window revoked", [node.commissioning(), node.window, node.failsafe_deadline], [false, nil, nil])
  # A handshake does not outlive its window, nor continue in the next one
  for close : [/ -> node.command("MtrJoin", "0"), / -> pass(901), / -> node.command("MtrJoin", "1")]
    node.command("MtrJoin", "1")
    check("no session yet", pase(16, 2), nil)
    close()
    check("handshake ended", pase_end(16, []), nil)
  end
  # A commissioner in time may finish after the window has ended
  node.command("MtrJoin", "1")
  pass(890)
  p = pase(16)
  check("in time", code(arm(p, 100)), 0)
  pass(50)
  check("window over", [node.commissioning(), node.window != nil], [true, true])
  pass(51)
  pass(0)
  check("commissioner gone", [node.commissioning(), node.window], [false, nil])
end
test_pase_end()

# Only the owner uses the fail-safe (16)
def test_owner()
  files["fabric1"] = fabric(1, 1).encode()
  files["fabric2"] = fabric(2, 2).encode()
  boot()
  var a = case_session(node.fabrics[0], 1).ctx
  var b = case_session(node.fabrics[1], 2).ctx
  var csr = def (ctx) return code(invoke(ctx, 0x3E, 4, T().bin(0, bytes(-32)))) end
  var wifi = def (ctx) return code(invoke(ctx, 0x31, 2, T().bin(0, bytes("41")).bin(1, bytes("42")))) end
  check("not armed", [code(invoke(a, 0x30, 4)), csr(a), wifi(a), code(add_noc(a, id(1), 8)),
    invoke(a, 0x3E, 0x0B, T().bin(0, root))], [3, 0xCA, 0xCA, 0xCA, 0xCA])
  check("disarm nothing", code(arm(a, 0)), 0)
  check("armed by the first", [code(arm(a, 60)), code(arm(b, 60)), code(arm(b, 0))], [0, 4, 4])
  check("other administrator", [csr(b), wifi(b), invoke(b, 0x3E, 0x0B, T().bin(0, root)), code(invoke(b, 0x30, 4))],
    [0xCA, 0xCA, 0xCA, 2])
  check("still armed", node.failsafe_held(node.find_session(a)), true)
  journal = []
  check("network changed", [wifi(a), code(invoke(a, 0x30, 4))], [0, 0])
  check("only the network", [journal.find("wifi") != nil, journal.find("save fabric1"), node.failsafe_deadline],
    [true, nil, nil])
  check("free again", [code(arm(b, 60)), code(arm(a, 60))], [0, 4])
  pass(60)
  check("deadline passed", code(arm(a, 60)), 0)
  for i : 0 .. 16
    newmota.now += 50000
    check("extended", code(arm(a, 60)), 0)
  end
  check("not without end", node.failsafe_deadline - newmota.now, 50000)
  pass(50)
  check("undone", node.failsafe_deadline, nil)
  node.command("MtrJoin", "1")
  check("the window is for a commissioner", code(arm(a, 60)), 4)
  var p = pase(16)
  check("who gets it", [code(arm(p, 60)), code(arm(a, 60))], [0, 4])
  check("revoke", invoke(a, 0x3C, 2), 0)
  check("undone for the commissioner", [node.commissioning(), node.window, code(arm(a, 60))], [false, nil, 0])
end
test_owner()

# A fabric exists once, and a rollback leaves nothing behind (15)
def test_conflict()
  boot()
  var a = case_session(node.fabrics[0], 1).ctx
  arm(a, 60)
  check("root", invoke(a, 0x3E, 0x0B, T().bin(0, root)), 0)
  check("conflict", [code(add_noc(a, id(1), 2)), size(node.fabrics), node.pending], [9, 2, nil])
  check("another fabric", [code(add_noc(a, id(1), 3)), size(node.fabrics)], [0, 3])
  check("handed over", [code(arm(a, 60)), code(invoke(a, 0x30, 4))], [4, 2])
  var c = case_session(node.fabrics[2], 1).ctx
  check("the new one owns it", code(arm(c, 60)), 0)
  node.remove_fabric(node.fabrics[2])
  check("rolled back", [size(node.fabrics), node.failsafe_deadline, files.contains("fabric3")], [2, nil, false])
  # An undone UpdateNOC keeps the list written meanwhile, also in flash
  var update = def ()
    arm(a, 60)
    invoke(a, 0x3E, 4, T().bin(0, bytes(-32)).bool(1, true))
    var noc = certificate(public_of(node.pending_key), public_of(root_key), 61, 1)
    return code(invoke(a, 0x3E, 7, T().bin(0, noc)))
  end
  check("update", [update(), node.fabrics[0].node_id], [0, id(61)])
  check("list meanwhile", [write_acl(a, [viewer(5)]), stored_acl(1)], [[0], 1])
  # The sessions of the undone identity end with it. Until then the stored ones are those from before.
  var before = files.find("sessions1")
  var other = case_session(node.fabrics[0], 5).ctx
  node.save_sessions(node.fabrics[0])
  check("record from before", files.find("sessions1"), before)
  journal = []
  arm(a, 0)
  check("update undone", [node.fabrics[0].node_id, acl_size(node.fabrics[0]), stored_acl(1)], [id(50), 2, 2])
  check("sessions ended", [node.find_session(a), node.find_session(other), journal.find("send " + str(a)) != nil],
    [nil, nil, true])
  check("none stored", size(matter.tlv(files["sessions1"])[1]), 0)
  check("answer may repeat", [natives.contains(a), natives.contains(other)], [true, true])
  for i : 0 .. 4 pass(1) end        # one at a time
  check("closed", [natives.contains(a), natives.contains(other)], [false, false])
  a = case_session(node.fabrics[0], 1).ctx
  # Removing a fabric during its UpdateNOC does not bring it back
  check("update again", update(), 0)
  node.remove_fabric(node.fabrics[0])
  pass(61)
  check("removed", [size(node.fabrics), files.contains("fabric1")], [1, false])
  files["fabric1"] = fabric(1, 1).encode()
end
test_conflict()

# Who has to have signed what, and who may sign (15)
def test_signatures()
  boot()
  var keys = [bytes(-32), bytes(-32), bytes(-32)]
  for i : 0 .. 2 keys[i][0] = i + 6 end
  var public = def (i) return public_of(keys[i]) end
  var top = public_of(root_key)
  var node_cert = certificate(public(0), public(1), 60, 1)
  var intermediate = def (issuer, fabric_id, authority) return certificate(public(1), issuer, nil, fabric_id, authority) end
  for row : [["root alone", certificate(public(0), top, 60, 1), nil, true],
             ["another root", certificate(public(0), public(2), 60, 1), nil, false],
             ["intermediate", node_cert, intermediate(top, nil, true), true],
             ["for this fabric", node_cert, intermediate(top, 1, true), true],
             ["for another fabric", node_cert, intermediate(top, 2, true), false],
             ["of another root", node_cert, intermediate(public(2), nil, true), false],
             ["not its signature", certificate(public(0), public(2), 60, 1), intermediate(top, nil, true), false],
             ["a node that issues", node_cert, certificate(public(1), top, 61, 1), false],
             ["no certificate", node_cert, bytes("00"), false]]
    check(row[0], node.chain_valid(row[1], row[2], root), row[3])
  end
  # A handshake and AddNOC both ask
  var a = case_session(node.fabrics[0], 1).ctx
  arm(a, 60)
  invoke(a, 0x3E, 0x0B, T().bin(0, certificate(top, top, nil, nil)))
  root_key[0] = 5
  check("AddNOC", code(add_noc(a, id(1), 9)), 3)
  root_key[0] = 9
  arm(a, 0)
end
test_signatures()

# Access Control lists: one or several messages, all or nothing (6)
def test_write()
  boot()
  var f = node.fabrics[0]
  var s = case_session(f, 1)
  var a = s.ctx
  check("one message", [write_acl(a, [[admin(1), viewer(5)]]), acl_size(f), stored_acl(1)], [[0], 2, 2])
  # The first message alone would lock the administrator out before the rest arrives
  journal = []
  check("first part", write_acl(a, [[]], true, 500), [0])
  check("not in force", [acl_size(f), stored_acl(1), read(a, 0x1F, 4)], [2, 2, 4])
  check("second part", write_acl(a, [viewer(6), viewer(7)], true, 500), [0, 0])
  check("no save so far", journal.find("save fabric1"), nil)
  check("last part", write_acl(a, [admin(1)], false, 500), [0])
  check("in force", [acl_size(f), stored_acl(1)], [3, 3])
  check("append to the list there is", [write_acl(a, [viewer(8)]), acl_size(f)], [[0], 4])
  check("full", [write_acl(a, [viewer(9)]), acl_size(f)], [[0x89], 4])
  # An error, a new exchange, a lost peer or a failed save keep the old list
  check("bad entry", write_acl(a, [[admin(1)], {1: 6, 2: 2, 3: nil, 4: nil}], true, 501), [0, 0x87])
  check("the rest of it", [write_acl(a, [viewer(5)], false, 501), acl_size(f), stored_acl(1)], [[0x87], 4, 4])
  write_acl(a, [[admin(1)]], true, 502)
  check("abandoned", [write_acl(a, [admin(2)], false, 503), acl_size(f)], [[0x89], 4])
  write_acl(a, [[admin(1)]], true, 504)
  node.message(a, 504, true, 0xFFFF, 0, bytes())
  check("lost", [write_acl(a, [admin(2)], false, 504), acl_size(f)], [[0x89], 4])
  fail_saves = 1
  check("not saved", [write_acl(a, [[admin(1)]]), acl_size(f), stored_acl(1)], [[1], 4, 4])
  # Another administrator takes the right away in between
  write_acl(a, [[admin(1)]], true, 505)
  f.acl = [admin(2)]
  check("right lost", [write_acl(a, [viewer(5)], false, 505), acl_size(f), f.acl[0][3]], [[0x7E], 1, [2]])
  f.acl = [admin(1)]
  # What the checks could not work with, or would grant everything
  for e : [{1: 6, 2: 2, 3: nil, 4: nil}, {1: 0, 2: 2, 3: nil, 4: nil}, {1: 1, 2: 1, 3: nil, 4: nil},
           {1: 1, 2: 2, 3: nil, 4: [{}]}]
    check("refused entry " + str(e), write_acl(a, [[e]]), [0x87])
  end
  check("valid entries", write_acl(a, [[admin(1), {1: 3, 2: 2, 3: [bytes("01000100FDFFFFFF")], 4: [{0: 6}, {1: 1}]},
    {1: 4, 2: 3, 3: [1], 4: [{0: 6, 2: 0x0100}]}, {1: 1, 2: 2, 3: [], 4: []}]]), [0])
end
test_write()

# Who may do what (7)
def test_rights()
  boot()
  var f = node.fabrics[0]
  var s = case_session(f, 5, [0x00020003])
  var c = s.ctx
  var out = node.endpoints[1].id
  var grant = def (privilege, subject, targets) f.acl = [{1: privilege, 2: 2, 3: subject, 4: targets}] end
  f.acl = [admin(1)]
  check("stranger", [read(c, 0x28, 0), invoke(c, 6, 1, nil, out), read(c, 0x1F, 4)], ["status 126", 0x7E, "status 126"])
  check("learns nothing", [read(c, 0x9999, 0), read(c, 6, 0, 77), invoke(c, 6, 1, nil, 77)],
    ["status 126", "status 126", 0x7E])
  # A tag counts from its version on
  for row : [["02000200FDFFFFFF", 1], ["03000200FDFFFFFF", 1], ["04000200FDFFFFFF", 0], ["02000300FDFFFFFF", 0]]
    grant(1, [bytes(row[0])], nil)
    check("tag " + row[0], read(c, 0x28, 0) != "status 126", row[1] == 1)
  end
  grant(3, [5], [{2: node.endpoints[1].device_types[0][0]}])
  check("device type", [invoke(c, 6, 1, nil, out), read(c, 0x28, 0)], [0, "status 126"])
  grant(3, [5], [{0: 6, 2: 0x7777}])
  check("other device type", invoke(c, 6, 1, nil, out), 0x7E)
  grant(3, [5], [{0: 6, 1: out}])
  check("operator", [invoke(c, 6, 1, nil, out), invoke(c, 3, 0, T().uint(0, 1), out), write_acl(c, [[admin(5)]])],
    [0, 0x7E, [0x7E]])
  # Events need View on their cluster
  var events = def ()
    var w = matter.Tlv().st(nil).arr(1).lst(nil).close().close().bool(3, true).uint(0xFF, 13).close()
    return size(matter.tlv(message(c, 1, 2, w.b)[1]).find(2, []))
  end
  check("no event", events(), 0)
  grant(1, [5], [{0: 0x28}])
  check("event", events(), 1)
  # Camera: what the data model asks for
  var streams = global.Matter_CameraStreams
  for row : [[0, 1], [0x18, 4], [0x1D, 4], [0x1E, 4], [0x1F, 4], [0x20, 4]]
    check("read camera " + str(row[0]), streams.read_privilege(streams, row[0]), row[1])
  end
  for row : [[0x18, 4], [0x1D, 4], [0x1E, 4]]
    check("write camera " + str(row[0]), streams.write_privilege(streams, row[0]), row[1])
  end
  for row : [[0, 4], [2, 4], [3, 4], [6, 4], [7, 4], [0x0A, 4], [0x0B, 5], [0x0C, 3]]
    check("invoke camera " + str(row[0]), streams.invoke_privilege(streams, row[0]), row[1])
  end
  # The administrator entry of AddNOC opens everything a controller reads
  f.acl = [admin(1)]
  var a = case_session(f, 1).ctx
  for e : node.endpoints
    for cluster : e.clusters
      for attribute : cluster.all_attributes()
        check("administrator reads", read(a, cluster.id(), attribute, e.id) != "status 126", true)
      end
    end
  end
end
test_rights()

# Sessions across restarts: a record with a higher limit is in flash before the first message (2)
def test_restart()
  boot()
  var s = case_session(node.fabrics[0], 1)
  node.save_sessions(node.fabrics[0])
  check("reserved once saved", journal[-2 .. ], ["save sessions1", "saved " + str(s.ctx)])
  journal = []
  fail_saves = 1
  node.save_sessions(node.fabrics[0])
  check("not when it failed", journal, ["failed sessions1"])
  boot()
  var ctx = node.sessions[0].ctx
  check("raised once at the start", journal, ["save sessions1", "saved " + str(ctx), "save events"])
  check("works", read(ctx, 0x3E, 5), 1)
end
test_restart()
"""


class MatterAccessTest(unittest.TestCase):
    maxDiff = None

    def test_node(self):
        result = matter_host.run(CLASSES, matter_host.NODE + RUNNER)
        self.assertEqual(result.stdout, "failures 0\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
