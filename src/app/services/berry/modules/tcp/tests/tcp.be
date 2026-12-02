# Optional TCP checks against tcp_peer.py on a PC; see README.md in this folder.
#   load('/tcp.be')
#   tcp_test.run('192.168.1.10')    client cases, with the peer running
#   tcp_test.serve()                server cases, driven by: python3 tcp_peer.py <device address>
#   tcp_test.stop()
class tcp_test
  static var ECHO = 5900, BURST = 5901, SINK = 5902, STALL = 5903, CONTROL = 5904, CLOSED = 5999
  static var SERVER = 8880
  static var peer, steps, held, heap
  static var server, clients, counted

  # Runs one step per timer callback, so each stays below the four-second script limit.
  static def run(peer)
    tcp_test.peer = peer
    tcp_test.held = []
    tcp_test.steps = [
      ['echo 1 byte', / -> tcp_test.echo(1)],
      ['echo 1460 bytes', / -> tcp_test.echo(1460)],
      ['echo 20480 bytes', / -> tcp_test.echo(20480)],
      ['closed port', / -> tcp_test.refused(tcp_test.peer, tcp_test.CLOSED, 1000)],
      ['unreachable host', / -> tcp_test.refused('192.0.2.1', 80, 500)],
      ['unknown host name', / -> tcp_test.refused('no-such-host.invalid', 80, 500)],
      ['peer sends and closes', / -> tcp_test.burst()],
      ['writebytes then close', / -> tcp_test.sink()],
      ['peer stops reading', / -> tcp_test.stall()],
      ['drop while connecting', / -> tcp_test.drop()],
      ['connection limit', / -> tcp_test.limit()],
      ['udp', / -> tcp_test.udp_echo()]
    ]
    for i: 1..10
      tcp_test.steps.push([format('cycles %d/10', i), / -> tcp_test.cycles()])
    end
    tcp_test.heap = tcp_test.free_heap()
    tcp_test.next()
  end

  static def next()
    if size(tcp_test.steps) == 0
      print(format('TCP: done, free heap %s KB before, %s KB after', tcp_test.heap, tcp_test.free_heap()))
      return
    end
    var step = tcp_test.steps.pop(0)
    var started = newmota.millis()
    var result
    try
      result = step[1]()
    except .. as error, message
      result = format('%s: %s', error, message)
    end
    var verdict = result == true ? 'PASS' : result == nil ? 'SKIP' : 'FAIL'
    print(format('TCP: %s %s (%d ms) %s', verdict, step[0], newmota.millis() - started,
      result == true || result == nil ? '' : str(result)))
    newmota.set_timer(100, tcp_test.next)
  end

  static def free_heap()
    return newmota.cmd('_Status 4')['StatusMEM']['Heap']
  end

  static def pattern(length)
    var block = bytes()
    for i: 0..255
      block.add((i * 7 + 3) & 0xFF)
    end
    var data = bytes()
    while size(data) < length
      data .. block
    end
    data.resize(length)
    return data
  end

  static def refused(host, port, timeout)
    var tcp = tcpclientasync()
    return tcp.connect(host, port, timeout) == false && tcp.connected() == false
  end

  # Interleaves write and readbytes, as a polling script does.
  static def echo(length)
    var tcp = tcpclientasync()
    if !tcp.connect(tcp_test.peer, tcp_test.ECHO, 1000) return 'no connection' end
    var out = tcp_test.pattern(length)
    var back = bytes()
    var sent = 0
    var stop = newmota.millis(3000)
    while size(back) < length && tcp.connected() && !newmota.time_reached(stop)
      if sent < length sent += tcp.write(out, sent) end
      if tcp.available() back .. tcp.readbytes() else newmota.delay(1) end
    end
    if length == 1 print(tcp.info()) end
    tcp.close()
    return back == out ? true : format('%d of %d bytes', size(back), length)
  end

  # Everything must arrive although the peer closed at once, also after a slow start.
  static def burst()
    var tcp = tcpclientasync()
    if !tcp.connect(tcp_test.peer, tcp_test.BURST, 1000) return 'no connection' end
    for i: 1..10 newmota.delay(50) end
    var data = bytes()
    var stop = newmota.millis(3000)
    while tcp.connected() && !newmota.time_reached(stop)
      if tcp.available() data .. tcp.readbytes(1000) else newmota.delay(5) end
    end
    return data == tcp_test.pattern(20000) ? true : format('%d of 20000 bytes', size(data))
  end

  static def ask(request)
    var tcp = tcpclientasync()
    var reply = ''
    if tcp.connect(tcp_test.peer, tcp_test.CONTROL, 1000) && tcp.writebytes(request)
      var stop = newmota.millis(1000)
      while tcp.connected() && reply == '' && !newmota.time_reached(stop)
        reply = tcp.read()
        if reply == '' newmota.delay(10) end
      end
    end
    tcp.close()
    return reply
  end

  static def sink()
    var tcp = tcpclientasync()
    if !tcp.connect(tcp_test.peer, tcp_test.SINK, 1000) return 'no connection' end
    var written = tcp.writebytes(tcp_test.pattern(8000))
    tcp.close()
    if !written return 'writebytes failed' end
    for i: 1..10 newmota.delay(50) end
    var reply = tcp_test.ask('sink')
    return reply == '8000 ok' ? true : 'peer reports: ' + reply
  end

  static def stall()
    var tcp = tcpclientasync()
    if !tcp.connect(tcp_test.peer, tcp_test.STALL, 1000) return 'no connection' end
    var started = newmota.millis()
    var written = tcp.writebytes(tcp_test.pattern(30000))
    var elapsed = newmota.millis() - started
    if written return 'writebytes returned true' end
    return elapsed >= 1900 && elapsed < 3900 && tcp.connected() == false ? true : format('%d ms', elapsed)
  end

  static def drop()
    if !tcpclientasync().connect('192.0.2.1', 80) return 'connect did not start' end
    newmota.gc()
    return true
  end

  static def limit()
    var count = 0
    while count < 20
      var tcp = tcpclientasync()
      if !tcp.connect(tcp_test.peer, tcp_test.ECHO, 500) break end
      tcp_test.held.push(tcp)
      count += 1
    end
    for tcp: tcp_test.held tcp.close() end
    tcp_test.held = []
    print('TCP: connections at once:', count)
    return count == 4 || count == 6 ? true : count
  end

  static def cycles()
    for i: 1..20
      var tcp = tcpclientasync()
      if !tcp.connect(tcp_test.peer, tcp_test.ECHO, 1000) return format('cycle %d failed', i) end
      tcp.close()
    end
    newmota.gc()
    return true
  end

  static def udp_echo()
    import global
    if !global.contains('udp') return nil end
    var socket = global.udp()
    if !socket.send(tcp_test.peer, tcp_test.ECHO, bytes('0102')) return 'send failed' end
    var stop = newmota.millis(1000)
    var packet
    while packet == nil && !newmota.time_reached(stop)
      packet = socket.read()
      if packet == nil newmota.delay(10) end
    end
    socket.close()
    return packet == bytes('0102') ? true : str(packet)
  end

  # The first byte a client sends selects what happens to the rest:
  #   E echoes, C counts, Q answers with the count and resets it, R reopens the server.
  static def serve()
    tcp_test.stop()
    tcp_test.server = tcpserver(tcp_test.SERVER)
    tcp_test.clients = []
    tcp_test.counted = 0
    print('TCP: server on port', tcp_test.SERVER)
    newmota.set_timer(10, tcp_test.poll, 'tcp_test')
  end

  static def stop()
    newmota.remove_timer('tcp_test')
    if tcp_test.server tcp_test.server.close() end
    tcp_test.server = nil
    if tcp_test.clients
      for client: tcp_test.clients client[0].close() end
    end
    tcp_test.clients = nil
  end

  static def poll()
    newmota.set_timer(10, tcp_test.poll, 'tcp_test')
    while tcp_test.server.hasclient()
      tcp_test.clients.push([tcp_test.server.acceptasync(), nil, bytes()])
    end
    var i = 0
    while i < size(tcp_test.clients)
      if tcp_test.handle(tcp_test.clients[i])
        i += 1
      else
        tcp_test.clients[i][0].close()
        tcp_test.clients.remove(i)
      end
    end
  end

  # client: [connection, mode, unsent output]. Returns false when the client is finished.
  static def handle(client)
    var tcp = client[0]
    var data = tcp.readbytes()
    if client[1] == nil && size(data) > 0
      client[1] = data[0]
      data = data[1..]
      if client[1] == 0x51 # Q
        client[2] = bytes().fromstring(str(tcp_test.counted))
        tcp_test.counted = 0
      elif client[1] == 0x52 # R: this connection must survive its listener
        tcp_test.server.close()
        tcp_test.server = tcpserver(tcp_test.SERVER)
        client[2] = bytes().fromstring('reopened')
      end
    end
    if client[1] == 0x45 client[2] .. data end
    if client[1] == 0x43 tcp_test.counted += size(data) end
    if size(client[2]) > 0
      var sent = tcp.write(client[2])
      client[2] = client[2][sent..]
    end
    return tcp.connected()
  end
end
