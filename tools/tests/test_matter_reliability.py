"""Reports, handshakes, limits and endpoint numbers of the Matter node, run on the host.

What the peer sees when the stack has no room, when it does not answer, and when the bridge changes.
Limits and answers follow connectedhomeip; matter_stack_test.cpp covers the native side.
"""

from __future__ import annotations

import unittest

import matter_host

CLASSES = ("base38", "certs", "tlv", "secure", "im", "model", "device", "client", "bridge")

MQTT = """
var mqtt = module("mqtt")
mqtt.subscribe = def (filter, callback) end
mqtt.publish = def (topic, payload) end
mqtt.connected = def () return false end
return mqtt
"""

RUNNER = """
matter.Client = global.Matter_Client
var config = nil                # of the bridge, as the store has it
var room = 99                   # messages that the native stack takes
var stack_send = matter.send
matter.send = def (ctx, exchange, initiator, protocol, opcode, b, reliable)
  if room <= 0 return false end
  room -= 1
  return stack_send(ctx, exchange, initiator, protocol, opcode, b, reliable)
end
files["fabric1"] = fabric(1, 1).encode()
files["fabric2"] = fabric(2, 1).encode()

def tick(ms)
  sent = []
  newmota.now += ms
  node.tick(newmota.now)
  return sent
end
def attribute_path(w, tag, ep, cluster, attr)
  w.lst(tag).uint(2, ep).uint(3, cluster).uint(4, attr).close()
end
def read_request(count)
  var w = matter.Tlv().st(nil).arr(0)
  for i : 1 .. count attribute_path(w, nil, 0, 0x28, i & 0x0F) end
  return w.close().bool(3, false).uint(0xFF, 13).close().b
end
def request(paths, floor_s, ceiling_s, keep)
  var w = matter.Tlv().st(nil).bool(0, keep == true).uint(1, floor_s).uint(2, ceiling_s).arr(3)
  for p : paths attribute_path(w, nil, p[0], p[1], p[2]) end
  return w.close().arr(4).lst(nil).close().close().bool(7, false).uint(0xFF, 13).close().b
end
def status(ctx, on, code, initiator)
  sent = []
  node.message(ctx, on, initiator == true, 1, 1, matter.Tlv().st(nil).uint(0, code).uint(0xFF, 13).close().b)
  return sent
end
var watched = [[0, 0x28, 5], [0, 0x1F, 2]]
# Subscribes and finishes the priming. Gives the subscription.
def subscribe(ctx, keep)
  message(ctx, 1, 3, request(watched, 0, 60, keep))
  status(ctx, exchange, 0, true)
  return node.im.subs[-1]
end
# The attributes a report holds, as [cluster, attribute]
def attributes(report)
  var out = []
  for r : matter.tlv(report[1], 600).find(1, []) out.push([r[1][1][3], r[1][1][4]]) end
  return out
end
def opcodes() var out = [] for m : sent out.push(m[0]) end return out end
def two_sessions()
  for name : ["sessions1", "sessions2"] matter.store_remove(name) end
  boot()
  room = 99
  return [case_session(node.fabrics[0], 1).ctx, case_session(node.fabrics[1], 1).ctx]
end

# A report waits for room and then holds everything (3)
def test_room()
  var ctx = two_sessions()[0]
  room = 0
  check("priming has to wait", message(ctx, 1, 3, request(watched, 0, 60)), nil)
  var sub = node.im.subs[0]
  check("not active yet", sub.active, false)
  room = 1
  check("priming goes out", [size(tick(250)), attributes(sent[0])], [1, [[0x28, 5], [0x1F, 2]]])
  check("no room for the answer", [size(status(ctx, exchange, 0, true)), sub.active], [0, false])
  room = 99
  tick(250)
  check("answer goes out", [opcodes(), sub.active], [[4], true])

  room = 0
  var last = sub.last_report, mark = sub.event_min
  node.changed(0, 0x28, 5)
  node.add_event(0, 0x28, 0, 1, matter.Tlv().st(7).close().b)
  check("no room", [size(tick(1000)), sub.last_report], [0, last])
  node.changed(0, 0x1F, 2)
  node.changed(0, 0x1F, 3)                # nobody asked for it
  check("still no room", [size(tick(1000)), sub.last_report], [0, last])
  room = 99
  tick(250)
  check("first change", [size(sent), attributes(sent[0]), sub.last_report], [1, [[0x28, 5]], newmota.now])
  check("with the event", size(matter.tlv(sent[0][1])[2]), 1)
  var on = sent[0][2]
  check("event not confirmed", sub.event_min, mark)
  check("one at a time", size(tick(5000)), 0)
  status(ctx, on, 0)
  check("confirmed", sub.event_min, node.next_event)
  check("the change meanwhile", [size(tick(250)), attributes(sent[0])], [1, [[0x1F, 2]]])
  status(ctx, sent[0][2], 0)
  check("nothing left", [size(tick(1000)), size(node.im.reports)], [0, 0])
  check("keep-alive", [size(tick(60000)), attributes(sent[0])], [1, []])
end
test_room()

# At most four reports start at a time, and every subscription gets its turn (3)
def test_turns()
  var ctx = two_sessions()
  for c : ctx for i : 0 .. 2 subscribe(c, true) end end
  check("subscriptions", size(node.im.subs), 6)
  var served = {}
  for round : 0 .. 2
    node.changed(0, 0x28, 5)            # all of them, all the time
    var reports = tick(250)
    check("four", size(reports), 4)
    for m : reports.copy()
      served[matter.tlv(m[1])[0]] = true
      status(m[3], m[2], 0)
    end
  end
  check("all served", size(served), 6)
end
test_turns()

# What fails ends alone (3)
def test_failures()
  var ctx = two_sessions()[0]
  for i : 0 .. 2 subscribe(ctx, true) end
  node.changed(0, 0x28, 5)
  var reports = tick(250).copy()
  check("reports", size(reports), 3)
  node.message(ctx, reports[1][2], false, 0xFFFF, 0, bytes())
  var left = []
  for sub : node.im.subs left.push(sub.id) end
  check("one lost", [size(left), left.find(matter.tlv(reports[1][1])[0])], [2, nil])
  status(ctx, reports[0][2], 0)
  tick(29000)
  check("in time", size(node.im.subs), 2)
  tick(1000)
  check("no answer", [size(node.im.subs), size(node.im.reports)], [1, 0])
  check("the others go on", size(tick(60000)), 1)
  status(ctx, sent[0][2], 0x7D)
  check("refused", size(node.im.subs), 0)
  message(ctx, 1, 3, request(watched, 0, 60))
  check("priming", size(node.im.subs), 1)
  tick(30000)
  check("priming without an answer", size(node.im.subs), 0)
  # A read in several parts
  check("first part", message(ctx, 1, 2, read_request(100))[0], 5)
  check("waits", size(node.im.reports), 1)
  room = 0
  check("no room", size(status(ctx, exchange, 0, true)), 0)
  room = 99
  check("next part", [size(tick(250)), sent[0][2]], [1, exchange])
  tick(30000)
  check("abandoned", size(node.im.reports), 0)
end
test_failures()

# A cluster whose value cannot be read while `broken`
var broken = false
class Broken : matter.Cluster
  static var CLUSTER = 0x7777
  static var ATTRIBUTES = [0]
  def read(device, session, attr, w, t)
    if broken raise "memory_error" end
    w.uint(t, 1)
    return true
  end
end

# A report that cannot be built holds up nothing else (review 1)
def test_broken_report()
  var ctx = two_sessions()
  node.endpoints[0].clusters.push(Broken(node.endpoints[0]))
  var raised = def (action) try action() return nil except .. as e return e end end
  message(ctx[0], 1, 3, request([[0, 0x7777, 0]], 0, 60))
  status(ctx[0], exchange, 0, true)
  var bad = node.im.subs[0]
  var good = subscribe(ctx[1])
  broken = true
  node.changed(0, 0x7777, 0)
  node.changed(0, 0x28, 5)
  check("raises once", [raised(/ -> tick(250)), raised(/ -> tick(250))], ["memory_error", nil])
  check("the other reports", [size(sent), sent[0][3]], [1, ctx[1]])
  status(ctx[1], sent[0][2], 0)
  check("keeps ticking", raised(/ -> tick(29000)), nil)
  check("still there", node.im.subs.find(bad) != nil, true)
  check("given up", [raised(/ -> tick(1000)), node.im.subs.find(bad), size(node.im.subs)], [nil, nil, 1])
  node.changed(0, 0x1F, 2)
  check("the other goes on", [size(tick(250)), attributes(sent[0])], [1, [[0x1F, 2]]])
  status(ctx[1], sent[0][2], 0)
  # The same at the first report, and for a read
  check("priming raises", raised(/ -> message(ctx[0], 1, 3, request([[0, 0x7777, 0]], 0, 60))), "memory_error")
  check("read raises", raised(/ -> read(ctx[0], 0x7777, 0)), "memory_error")
  check("ticks", [raised(/ -> tick(250)), raised(/ -> tick(30000))], [nil, nil])
  check("nothing left", [size(node.im.reports), node.im.subs == [good]], [0, true])
  broken = false
end
test_broken_report()

# However many subscriptions end at once, the flash is written once (review 2)
def test_saves()
  var ctx = two_sessions()[0]
  var saves = def ()
    var count = 0
    for j : journal if j == "save sessions1" count += 1 end end
    journal = []
    return count
  end
  var fill = def () for i : 0 .. 2 subscribe(ctx, true) end saves() end
  fill()
  message(ctx, 0, 0x40, bytes("0000000000000300"))
  check("closed", [saves(), size(node.im.subs), size(matter.tlv(files["sessions1"])[2])], [1, 0, 0])
  ctx = case_session(node.fabrics[0], 1).ctx
  fill()
  message(ctx, 1, 3, request(watched, 0, 60))
  check("replaced", [saves(), size(node.im.subs)], [1, 1])
  status(ctx, exchange, 0, true)
  fill()
  natives.remove(ctx)
  tick(250)
  check("evicted", [saves(), size(node.im.subs)], [1, 0])
end
test_saves()

# A fabric that is rolled back leaves no record of its sessions (review 6)
def test_rollback()
  var ctx = two_sessions()[0]
  subscribe(ctx)
  node.pending = node.fabrics[0]
  node.failsafe_owner = node.pending
  matter.store_remove("sessions1")
  node.failsafe_expired()
  tick(250)
  tick(3000)
  check("no record", [files.contains("sessions1"), size(node.im.subs)], [false, 0])
end
test_rollback()

# Paths of writes and commands name everything (review 8)
def test_paths()
  var ctx = two_sessions()[0]
  var valid = [0, 0x28, 5]              # NodeLabel
  var send = def (opcode, paths)
    var w = matter.Tlv().st(nil).bool(0, false).bool(1, false).arr(2)
    for p : paths
      w.st(nil).lst(opcode == 6 ? 1 : 0)
      for i : 0 .. 2 if p[i] != nil w.uint(opcode == 6 ? i + 2 : i, p[i]) end end
      w.close()
      if opcode == 6 w.str(2, "x") else w.st(1).close() end
      w.close()
    end
    var answer = message(ctx, 1, opcode, w.close().uint(0xFF, 13).close().b)
    return answer[0] == 1 ? matter.tlv(answer[1])[0] : answer[0]
  end
  for opcode : [6, 8]
    check("whole path", send(opcode, [valid]), opcode + 1)
    for missing : 0 .. 2
      var p = valid.copy()
      p[missing] = nil
      check("no part " + str(missing), send(opcode, [p]), 0x80)
      check("behind a whole one", send(opcode, [valid, p]), 0x80)
    end
  end
  var w = matter.Tlv().st(nil).bool(0, false).bool(1, false).arr(2).st(nil).close().close().close()
  check("no path", [message(ctx, 1, 6, w.b)[0], message(ctx, 1, 8, w.b)[0]], [1, 1])
end
test_paths()

# A controller that comes back on a new session, and after a restart of the device (3)
def test_return()
  var ctx = two_sessions()
  var sub = subscribe(ctx[0])
  subscribe(ctx[1])
  var again = case_session(node.fabrics[0], 1).ctx
  subscribe(again)
  check("old one replaced", [size(node.im.subs), node.im.subs.find(sub)], [2, nil])
  check("others kept", node.im.subs[0].session.ctx, ctx[1])
  var id = node.im.subs[1].id
  boot()
  var restored
  for s : node.im.subs if s.id == id restored = s end end
  check("restored", [size(node.im.subs), restored.active], [2, true])
  tick(250)
  check("full report", [size(sent), attributes(sent[0])], [2, [[0x28, 5], [0x1F, 2]]])
  for m : sent.copy() status(m[3], m[2], 0) end
  node.changed(0, 0x1F, 2)
  check("then changes", [size(tick(250)), attributes(sent[0])], [2, [[0x1F, 2]]])
  # A record too long would keep the sessions from getting a new counter limit
  var paths = []
  for i : 0 .. 99 paths.push([0, 0x28, i]) end
  ctx = two_sessions()[0]
  for i : 0 .. 3
    message(ctx, 1, 3, request(paths, 0, 60, true))
    while size(sent) > 0 && sent[-1][0] == 5 status(ctx, exchange, 0, true) end
  end
  check("subscriptions", size(node.im.subs) >= 4, true)
  check("record fits", [size(files["sessions1"]) <= 4096, size(files["sessions1"]) > 3000], [true, true])
end
test_return()

# How much one message may hold (5)
def test_limits()
  var ctx = two_sessions()[0]
  check("every path of a datagram", [size(read_request(107)) <= 1190, message(ctx, 1, 2, read_request(107))[0]], [true, 5])
  var answer = message(ctx, 1, 2, read_request(130))
  check("too many", [answer[0], matter.tlv(answer[1])[0]], [1, 0x80])
  for i : 1 .. 15 subscribe(ctx, true) end
  answer = message(ctx, 1, 3, request(watched, 0, 60, true))
  check("subscriptions", [answer[0], matter.tlv(answer[1])[0], size(node.im.subs)], [1, 0x89, 15])
  # A full Access Control list in one message
  var target = {0: 6, 1: 2}
  var e = {1: 5, 2: 2, 3: [1, 2, 3, 4], 4: [target, target, {0: 0x1F}]}
  check("full list", write_acl(ctx, [[e, e, e, e]]), [0])
  # Before authentication the small limit holds
  var w = matter.Tlv().st(nil).bin(1, bytes(-32)).uint(2, 7).uint(3, 0).arr(5)
  for i : 0 .. 130 w.null(nil) end
  answer = message(16, 0, 0x20, w.close().close().b)
  check("handshake", [answer[0], answer[1]], [0x40, bytes("0100000000000200")])
  node.fabrics[0].acl = [admin(1)]
end
test_limits()

# The flag of an action and the timed request before it have to agree (17)
def test_timed()
  var ctx = two_sessions()[0]
  var action = def (opcode, timed, before, late)
    exchange += 1
    if before message(ctx, 1, 0x0A, matter.Tlv().st(nil).uint(0, 1000).close().b, exchange) end
    if late tick(late) end
    var w = matter.Tlv().st(nil).bool(0, false).bool(1, timed).arr(2).close().uint(0xFF, 13).close()
    var answer = message(ctx, 1, opcode, w.b, exchange)
    return answer[0] == 1 ? matter.tlv(answer[1])[0] : 0
  end
  for opcode : [6, 8]
    check("timed", action(opcode, true, true), 0)
    check("plain", action(opcode, false, false), 0)
    check("only the flag", action(opcode, true, false), 0xC9)
    check("only the request", action(opcode, false, true), 0xC9)
    check("late", action(opcode, true, true, 2000), 0x94)
  end
end
test_timed()

# One handshake with a peer never blocks the next (10)
def test_handshakes()
  var ctx = two_sessions()[0]
  var session = node.find_session(ctx)
  var client = node.client
  var opened = 16
  var gone = []                 # contexts the native stack has lost
  var limit = matter.max_message
  matter.max_message = def (c) return gone.find(c) != nil ? 0 : limit(c) end
  matter.connect = def (via) opened += 0x100 return opened end
  matter.transport = def (c) return 0 end
  var answers = []
  var command = def ()
    client.invoke(session, 1, 0x0554, 1, nil, true, / code, fields -> answers.push(code))
    tick(250)
  end
  var start = def (name)
    answers = []
    journal = []
    var before = opened
    command()
    check(name + ": new connection", [opened, sent[0][0], size(client.connecting)], [before + 0x100, 0x30, 1])
  end
  var ended = def (name)
    check(name + ": ended", [answers, size(client.connecting), node.handshakes.contains(16)], [[nil], 0, false])
    check(name + ": closed", journal.find("remove " + str(opened)) != nil, true)
  end
  start("silent")
  tick(29900)
  tick(250)
  ended("silent")
  start("context lost")
  gone.push(opened)
  tick(250)
  ended("context lost")
  start("not delivered")
  node.message(opened, node.handshakes[16].exchange, false, 0xFFFF, 0, bytes())
  ended("not delivered")
  start("bad answer")
  node.message(opened, node.handshakes[16].exchange, false, 0, 0x31, bytes("1518"))
  ended("bad answer")
  # Only a whole report of success counts, and not one that comes before Sigma3
  for report : ["0000", "000000000000", "0000000000000100", "0000010000000000", "0100000000000000", ""]
    start("report " + report)
    if report != "" node.handshakes[16].msg3 = bytes("00") end
    node.message(opened, node.handshakes[16].exchange, false, 0, 0x40, report != "" ? bytes(report) : bytes(-8))
    ended("report " + report)
  end
  room = 0
  var before = opened
  answers = []
  command()
  check("no room for Sigma1", [answers, size(client.connecting), opened], [[nil], 0, before + 0x100])
  room = 99
  # Another peer got the slot: the old handshake ends and leaves the new one alone
  start("slot taken")
  var old = node.handshakes[16]
  message(16, 0, 0x20, matter.Tlv().st(nil).bin(1, bytes(-32)).uint(2, 7).uint(3, 0).close().b, 1)
  check("slot taken", [answers, size(client.connecting)], [[nil], 0])
  old.lost()
  old.finish(nil)
  check("new one stays", node.handshakes[16].ctx, 16)
  tick(30000)
  check("but not for ever", size(node.handshakes), 0)
  sent = []
  node.message(16, 1, false, 0, 0x31, bytes("1518"))
  check("answer to nothing", [size(sent), size(node.handshakes)], [0, 0])
  # A session that is lost with a request on it
  answers = []
  matter.transport = def (c) return 2 end
  command()
  check("sent", [sent[0][0], answers], [8, []])
  client.failed(ctx, client.requests[0]['key'] + 1)
  check("another exchange", size(client.requests), 1)
  gone.push(ctx)
  tick(250)
  check("session lost", [answers, size(client.requests)], [[nil], 0])
  # A fabric takes its handshakes with it
  gone = []
  matter.transport = def (c) return 0 end
  start("fabric")
  node.remove_fabric(node.fabrics[0])
  ended("fabric")
  files["fabric1"] = fabric(1, 1).encode()
  boot()
  client = node.client
  session = node.find_session(case_session(node.fabrics[0], 1).ctx)
  start("rollback")
  node.pending = node.fabrics[0]
  node.failsafe_owner = node.pending
  node.failsafe_expired()
  ended("rollback")
  matter.max_message = limit
  files["fabric1"] = fabric(1, 1).encode()
end
test_handshakes()

# A StatusReport has eight bytes (17)
def test_status_report()
  boot()
  var answer = message(16, 0, 0x22, matter.Tlv().st(nil).bin(1, bytes(-65)).close().b, 1)
  check("failure", answer[1], bytes("0100000000000200"))
  var ctx = case_session(node.fabrics[0], 1).ctx
  message(ctx, 0, 0x40, bytes("0100000000000300"))
  check("not a close", node.find_session(ctx) != nil, true)
  message(ctx, 0, 0x40, bytes("0000000000000300"))
  check("close", node.find_session(ctx), nil)
end
test_status_report()

# A number belongs to one actuator for good (9)
def test_numbers()
  import json
  var relays = [1]
  var stored_cmd = newmota.cmd
  newmota.cmd = def (c)
    if c == "Status 11"
      var state = {}
      for r : relays state["POWER" + str(r)] = "OFF" end
      return {'StatusSTS': state}
    end
    return stored_cmd(c)
  end
  # Starts with a bridge configuration. Gives the endpoint of each output.
  var start = def (devices)
    matter.Bridge = global.Matter_Bridge
    files["bridge"] = bytes().fromstring(json.dump(devices))
    boot()
    var out = {}
    var numbers = {}
    for e : node.endpoints
      check("used once", numbers.contains(e.id), false)
      numbers[e.id] = true
      if e.device_types[0][0] == 0x0E out['aggregator'] = e.id end
      for c : e.clusters
        if c.id() == 6
          var remote = classof(c.output) == matter.RemoteOutput ? c.output.remote.topic : "here"
          var name = remote + str(c.output.relay)
          if !out.contains(name) out[name] = e.id end
        elif c.id() == 0x0402
          out["sensor"] = e.id
        end
      end
    end
    return out
  end
  var relay = def (n) return {'type': 'relay', 'relay': n} end
  var probe = {'type': 'Temperature', 'filter': "DS18B20#Temperature"}
  files.remove("numbers")
  var first = start({})
  check("without a bridge", first, {"here1": 2})
  var given = {}
  var merge = def (name, now)
    for k : now.keys()
      if given.contains(k) check(name + ": same number for " + k, now[k], given[k])
      else
        for other : given.keys() check(name + ": " + k + " is not " + other, now[k] != given[other], true) end
        given[k] = now[k]
      end
    end
  end
  merge("first", first)
  merge("a bridge", start({'b': {'devices': [relay(1)]}}))
  check("aggregator", given['aggregator'], 1)
  relays = [1, 2]
  merge("more here", start({'b': {'devices': [relay(1)]}}))
  merge("another remote", start({'a': {'devices': [probe, relay(1), relay(2)]}, 'b': {'devices': [relay(1)]}}))
  merge("other order", start({'b': {'devices': [relay(1)]}, 'a': {'devices': [relay(2), relay(1), probe]}}))
  merge("a remote left", start({'a': {'devices': [relay(2)]}}))
  merge("a new one", start({'c': {'devices': [relay(1)]}, 'a': {'devices': [relay(2)]}}))
  merge("a relay left", start({'c': {'devices': [relay(1)]}}))
  merge("back again", start({'b': {'devices': [relay(1), relay(1)]}}))
  relays = [2]
  merge("one here left", start({}))
  check("all different", size(given), 8)
  # Names give way when the record is full, but their numbers do not come back
  var many = {}
  for i : 0 .. 150 many["long name of a sensor " + str(i) + "#Temperature"] = 100 + i end
  many['last'] = 250
  files["numbers"] = bytes().fromstring(json.dump(many))
  check("after a full record", start({}), {"here2": 251})
  check("shorter", [size(files["numbers"]) < 100, start({})], [true, {"here2": 251}])
end
test_numbers()
"""


class MatterReliabilityTest(unittest.TestCase):
    maxDiff = None

    def test_node(self):
        result = matter_host.run(CLASSES, matter_host.NODE + RUNNER, mqtt=MQTT)
        self.assertEqual(result.stdout, "failures 0\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
