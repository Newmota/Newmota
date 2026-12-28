# GC2145 camera sensor driver for Newmota's `cam` module (DVP, YUV: the chip makes the JPEG).
#
# Upload to the filesystem and start it from autoexec.be:
#   load("gc2145.be")  cam.register(GC2145())
# or build it in with the environment option `solidify` and only register it.
# WcResolution: 9 = 480x320, 10 = 640x480, 13 = 1280x720, with the SDK's settings for 20 frames per
# second.
#
# Register tables are ported from Beken's Armino SDK, ap/components/bk_peripheral/src/dvp/dvp_gc2145.c,
# Copyright 2020-2021 Beken, Apache License 2.0. Changes: the outputs stay off until stream(true),
# the size tables include their frame rate, and 1280x720 starts at row 240 of the sensor.

#@ solidify:GC2145
#@ requires:USE_WEBCAM

class GC2145
  static ADDR = 0x3C
  static ID = 0x2145

  # Register reset, 24 MHz input clock, YUYV with HSYNC and VSYNC active high, image tuning
  static INIT_REGS =
    "FEF0FEF0FEF0FC06F600F71DF884FA00F9FEF200FE00030404E209000A000B00" +
    "0C000D040EC00F061052122E17141822190E1A011B4B1C071D101E881F782003" +
    "214022A02416250126102D603001319033063401FE00807F812682FA83008402" +
    "86038803890385088A008B00B055C300C480C590C63BC746EC06ED04EE60EF90" +
    "B60190019100920093009400950496B097069840FE0040424100435B5E005F00" +
    "600061006200630064006500662067206820692076006A086B086C086D086E08" +
    "6F0870087108760072F07E3C7F00FE02481549004B0BFE00FE01010402C00304" +
    "0490053006900730088009000A820B110C101110137B17001C111E611F352040" +
    "22402320FE020F04FE01123515B010313E283FB04090410FFE02906C910392CB" +
    "943395849765A211FE00FE0280C1810882058308840A86F08750881589B08A30" +
    "8B10FE012104FE02A350A420A540A680AB40AE0CB346B464B638B701B92B3C04" +
    "3D154B064C20FE00FE021009110D1213131914271537164517531869197D1A8F" +
    "1B9D1CA91DBD1ECD1FD920E321EA22EF23F524F925FFFE00C620C72BFE02260F" +
    "27142819291E2A272B332C3B2D452E592F69307C3189329833AE34C035CF36DA" +
    "37E238E939F33AF93BFFFE02D132D232D340D6F0D710D8DADD14DE86ED80EE00" +
    "EF3FD8D8FE019F40FE01C214C30DC40CC815C90DCA0ABC24BD10BE0BB625B716" +
    "B815C500C600C700CB00CC00CD00BF07C000C100B900BA00BB00AA01AB01AC00" +
    "AD05AE06AF0EB00BB107B206B317B40EB50ED009D100D200D608D700D800D900" +
    "DA00DB00D30AD400D500A400A500A677A777A877A977A180A280FE01DF0DDC25" +
    "DD30E077E180E277E390E690E7A0E890E9A0FE00FE014F004F004B014F004C01" +
    "4D714E014C014D914E014C014D704E014C014D904E024C014DB04E024C014D8F" +
    "4E024C014D6F4E024C014DAF4E024C014DD04E024C014DF04E024C014DCF4E02" +
    "4C014DEF4E024C014D6E4E034C014D8E4E034C014DAE4E034C014DCE4E034C01" +
    "4D4D4E034C014D6D4E034C014D8D4E034C014DAD4E034C014DCD4E034C014D4C" +
    "4E034C014D6C4E034C014D8C4E034C014DAC4E034C014DCC4E034C014DCB4E03" +
    "4C014D4B4E034C014D6B4E034C014D8B4E034C014DAB4E034C014D8A4E044C01" +
    "4DAA4E044C014DCA4E044C014DCA4E044C014DC94E044C014D8A4E044C014D89" +
    "4E044C014DA94E044C024D0B4E054C024D0A4E054C014DEB4E054C014DEA4E05" +
    "4C024D094E054C024D294E054C024D2A4E054C024D4A4E054C024D8A4E064C02" +
    "4D494E064C024D694E064C024D894E064C024DA94E064C024D484E064C024D68" +
    "4E064C024D694E064C024DCA4E074C024DC94E074C024DE94E074C034D094E07" +
    "4C024DC84E074C024DE84E074C024DA74E074C024DC74E074C024DE74E074C03" +
    "4D074E074F01508051A85247533854C7560E58085B005C745D8B61DB62B86386" +
    "64C0650467A868B069006AA86BB06CAF6D8B6E506F1873F0700D716072807401" +
    "75017F0C7670775878A0795E7A547B58FE00FE02C001C144C2FDC304C4F0C548" +
    "C6FDC746C8FDC902CAE0CB45CCECCD48CEF0CFF0E30CE44BE5E0FE019F40FE00" +
    "FE00FE0240BF46CFFE00FE0024FFFE00"

  # Clock, sensor window, scaler, output window and exposure steps for 50 Hz light
  static REGS_480X320 =
    "FE00F71DF884F9FE0501065607000832FE01250026FA270428E229042AE22B04" +
    "2CE22D042EE23C60FE00FD01FA009001910092009300940095019640970198E0" +
    "99559A069B029C049D009E009F02A004A100A200"
  static REGS_640X480 =
    "FE00F885FA0009000A780B000CA00D030ED00F051010FD019001910092009300" +
    "9400950196E0970298800501065607030802FE01250126632704282929042A29" +
    "2B042C292D042E29FE00"
  static REGS_1280X720 =
    "FE00FD00F882FA0009000AF00B000CA00D020EE00F0510109001910092009300" +
    "9400950296D0970598000501065607000832FE01250026B1270228C429022AC4" +
    "2B022CC42D022EC4FE00"

  # Effects: P0:0x83, then the fixed Cb and Cr of P2:0xDA and P2:0xDB
  static EFFECTS = [[0x00, 0x00, 0x00], [0x01, 0x00, 0x00], [0x02, 0x00, 0x00],
    [0x02, 0xF0, 0x40], [0x02, 0xC0, 0xC0], [0x02, 0x50, 0xE0], [0x02, 0xD0, 0x28]]

  static modes = "9 480x320,10 640x480,13 1280x720"  # WcResolution values

  var wire, name, width, height, fps, xclk, yuv

  def init()
    self.name = "GC2145"
    self.xclk = 24000000
    self.yuv = true
    self.fps = 20
    self.width = 0
    self.height = 0
  end

  # --- register access -----------------------------------------------------

  def regs(hex)
    import cam
    return cam.write_regs(self.wire, self.ADDR, bytes(hex))
  end

  # Registers from 0xF0 on are the same in every page.
  def write(page, reg, value)
    import cam
    return cam.write_reg(self.wire, self.ADDR, 0xFE, page) &&
           cam.write_reg(self.wire, self.ADDR, reg, value)
  end

  def read(page, reg)
    import cam
    if !cam.write_reg(self.wire, self.ADDR, 0xFE, page) return nil end
    return cam.read_reg(self.wire, self.ADDR, reg)
  end

  def flag(page, reg, mask, enable)
    var current = self.read(page, reg)
    if current == nil return false end
    return self.write(page, reg, enable ? current | mask : current & ~mask)
  end

  # --- cam module interface ----------------------------------------------

  def detect()
    self.wire = newmota.wire_scan(self.ADDR)
    if self.wire == nil
      log("CAM: GC2145 not found on I2C 0x3C")
      return false
    end
    var high = self.read(0, 0xF0)
    var low = self.read(0, 0xF1)
    if high == nil || low == nil || (high << 8 | low) != self.ID
      log(format("CAM: unexpected sensor ID %s %s at 0x3C", high, low))
      return false
    end
    return true
  end

  def start(resolution)
    var table
    if resolution == 9
      table = self.REGS_480X320
      self.width = 480
      self.height = 320
    elif resolution == 10
      table = self.REGS_640X480
      self.width = 640
      self.height = 480
    elif resolution == 13
      table = self.REGS_1280X720
      self.width = 1280
      self.height = 720
    else
      log(format("CAM: GC2145 has no resolution %i", resolution))
      return false
    end
    return self.detect() && self.regs(self.INIT_REGS) && self.regs(table)
  end

  # Off: outputs off and the analog part powered down, for boards without a PWDN pin.
  def stream(on)
    if on return self.write(0, 0xFC, 0x06) && self.write(0, 0xF2, 0x0F) end
    return self.write(0, 0xF2, 0x00) && self.write(0, 0xFC, 0x01)
  end

  def set(key, value)
    if key == "mirror"       return self.flag(0, 0x17, 0x01, value)
    elif key == "flip"       return self.flag(0, 0x17, 0x02, value)
    elif key == "brightness" return self.write(2, 0xD5, (value * 16) & 0xFF)   # luma offset
    elif key == "contrast"   return self.write(2, 0xD3, 0x40 + value * 8)
    elif key == "saturation"
      return self.write(2, 0xD1, 0x32 + value * 8) && self.write(2, 0xD2, 0x32 + value * 8)
    elif key == "effect"
      var effect = self.EFFECTS[value]
      return self.write(2, 0xDA, effect[1]) && self.write(2, 0xDB, effect[2]) &&
             self.write(0, 0x83, effect[0])
    elif key == "ae_level"   return self.write(1, 0x13, 0x7B + value * 16)     # target luma
    elif key == "aec"        return self.flag(0, 0xB6, 0x01, value)
    elif key == "awb"        return self.flag(0, 0x82, 0x02, value)
    elif key == "raw_gma"    return self.flag(0, 0x80, 0x40, value)
    elif key == "lenc"       return self.flag(0, 0x80, 0x01, value)
    elif key == "colorbar"                                                     # test image
      return self.write(0, 0x8C, value ? 0x09 : 0x00) && self.write(0, 0x8D, 0x00)
    end
    return false
  end
end
