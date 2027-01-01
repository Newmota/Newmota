# Test: bytes methods must not leave dangling or overflowing buffers
# Regression tests for https://github.com/berry-lang/berry/issues/563 (items 1 to 4).
# Each case used to read or write freed or out-of-bounds memory; run under
# AddressSanitizer to catch a regression that does not crash.
# Parts 2, 5 and 6 expect the 32 KiB limit of a board without PSRAM.

def raises(f, err)
    try
        f()
    except .. as e
        return e == err
    end
    return false
end

# 1. A method that raises after growing the buffer must still store the new buffer
var b = bytes(24)
b.resize(32)
assert(raises(def () b.add("x") end, "type_error"))
for i: 0 .. size(b) - 1 b[i] = 0x55 end
assert(b == bytes("55" * 32))

b = bytes()
assert(raises(def () b.addfloat("x") end, "type_error"))
b.resize(100)
for i: 0 .. size(b) - 1 b[i] = 0xAA end
assert(b == bytes("AA" * 100))

# 2. Growing past the size limit raises instead of writing past the buffer
var a = bytes()
a.resize(32000)
var c = bytes()
c.resize(3000)
assert(raises(def () a.appendb64(c) end, "memory_error"))
assert(a.size() == 32000)
a[31999] = 1                  # buffer is still usable
assert(a[31999] == 1)

assert(raises(def () bytes().resize(40000) end, "memory_error"))
assert(raises(def () bytes(-40000) end, "memory_error"))

# 3. appendb64 with a huge length is clamped to the source
a = bytes("00")
a.appendb64(bytes("0011"), 1, 2147483647)
assert(a == bytes("0045513D3D"))     # 00 followed by "EQ=="
assert(a[1..].asstring() == "EQ==")

# 4. A bytes object appended to itself
b = bytes("01020304")
for i: 1 .. 6 b.append(b) end
assert(b == bytes("01020304" * 64))

b = bytes("0102")
for i: 1 .. 6 b .. b end
assert(b == bytes("0102" * 64))

b = bytes("AB" * 40)
var expected = b.copy().appendhex(b.copy())
b.appendhex(b)
assert(b == expected)

b = bytes("CD" * 40)
expected = b.copy().appendb64(b.copy())
b.appendb64(b)
assert(b == expected)

# 5. An object of exactly the size limit fits, one byte more does not
b = bytes(32768)
b.resize(32768)
assert(b.copy().size() == 32768)
b.resize(32764)
assert(b.copy().size() == 32764)
assert(raises(def () bytes(32769) end, "memory_error"))
b.resize(32768)
b[32767] = 7
for from: [0, 1, 2, 6, 7, 8]
    var part = b[from..32767]
    assert(part.size() == 32768 - from && part[-1] == 7)
end

# 6. add() fills the object up to the size limit and never drops bytes
def add_at(len, sz)
    b = bytes()
    b.resize(len)
    b.add(0x01020304, sz)
    return b.size()
end
for c: [[32764, 1], [32765, 1], [32767, 1], [32767, -1], [32766, 2], [32766, -2],
        [32765, 3], [32765, -3], [32764, 4], [32764, -4], [32768, 0]]
    var n = c[1] < 0 ? -c[1] : c[1]
    assert(add_at(c[0], c[1]) == c[0] + n)
    if n > 0 assert(b[-n..] == bytes().add(0x01020304, c[1])) end
end
for c: [[32768, 1], [32768, -1], [32767, 2], [32767, -2], [32766, 3], [32766, -3],
        [32765, 4], [32765, -4]]
    assert(raises(def () add_at(c[0], c[1]) end, "memory_error"))
    assert(b.size() == c[0])
end
for sz: [5, -5, "1"]
    assert(raises(def () add_at(32768, sz) end, "type_error"))
end
