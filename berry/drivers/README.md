# Berry drivers

Berry drivers for hardware that has no native driver. A driver is a class a script loads and
uses, not a demo: demos and benchmarks are in [`examples/`](../../examples/).

| Folder | Drivers | Needs |
|---|---|---|
| [`audio/`](audio/) | `es8311.be` (DAC and microphone ADC, amplifier enable pin), `es7210.be` (four-microphone ADC), `es8388.be` (stereo codec), `es8156.be` (stereo DAC), `es7243e.be` (stereo microphone ADC), `pcm5122.be` (stereo DAC, soft-mute pin), `tas58xx.be` (TAS5805M and TAS5825M Class-D amplifiers, power-down pin) | `USE_I2C`, `USE_I2S`; `USE_BERRY_GPIO` for the ES8311, PCM5122 and TAS58xx; see the [audio README](../../src/app/drivers/audio/README.md) |
| [`camera/`](camera/) | `ov2640.be` (DVP, JPEG), `gc2145.be` (DVP, YUV, for BK7258), `ov5647.be`, `imx219.be`, `ov02c10.be` (CSI); ISP tunings in `isp/` | `USE_WEBCAM` or `USE_CSI_WEBCAM`; see the [camera README](../../src/app/drivers/camera/README.md) |
| [`i2c/`](i2c/) | `i2c_driver.be`: Tasmota's `I2C_Driver` base class, finds the chip's bus with `newmota.wire_scan`; `ads1115.be` (four analog inputs), on `i2c_driver.be`. On `i2c_sensor.be` as well: `hdc1080.be`, `hdc2010.be`, `am2320.be`, `hyt.be`, `ens210.be`, `mcp9808.be` (climate), `spl06.be` (SPL06-007 and HP303B), `qmp6988.be`, `ms5837.be` (pressure), `tsl2561.be`, `tsl2591.be`, `veml7700.be`, `max44009.be`, `veml6075.be`, `si1145.be` (light and UV), `ina226.be`, `ina3221.be`, `max17043.be` (voltage, current, battery), `ap33772s.be` (USB PD sink) | `USE_I2C`; `USE_BERRY_SENSOR` and `USE_BERRY_DRIVERS` for all but `i2c_driver.be` |
| [`power/`](power/) | `axp202.be` (AXP202 power chip: LDO and DC-DC rails, charging, battery and VBUS readings), on `i2c_driver.be` | `USE_I2C`; a board class sets the rails in `/preinit.be` |
| [`serial/`](serial/) | `serial_driver.be`: `Serial_Driver` base class, finds whole frames in the bytes a UART device sends; `pms5003.be` (PMS5003, PMS7003 and PMS3003 particle sensors), on `serial_driver.be`. On `serial_sensor.be` as well: `sds011.be`, `hpma115.be`, `vindriktning.be` (particles), `mhz19.be`, `senseair.be`, `cm1106.be`, `hc8.be` (CO2), `ld2410.be` (presence radar), `tfmini.be`, `dyp.be`, `hrxl.be` (distance), `rg15.be` (rain). On `serial_reader.be` as well: `rdm6300.be`, `pn532.be` (tags), `gm861.be` (barcodes), `as608.be` (fingerprints) | `USE_SERIAL`; `USE_BERRY_DRIVERS` with `USE_BERRY_SENSOR` for the sensors, with `USE_MQTT` for the readers |
| [`spi/`](spi/) | `max31855.be` (thermocouple converter), `cc1101.be` (sub-GHz radio as receiver for `RFrecv`) | `USE_BERRY_SPI`; `USE_BERRY_SENSOR` and `USE_BERRY_DRIVERS` for the MAX31855; `USE_RC_SWITCH` for the CC1101; see the [spi module](../../src/app/services/berry/modules/spi/README.md) |
| [`display/`](display/) | `display_text.be`: Tasmota's `DisplayText` command | `USE_DISPLAY`, `USE_DISPLAY_FONTS`, `USE_DISPLAY_DRAW`, `USE_BERRY_DRIVERS`; see the [display README](../../src/app/drivers/display/README.md) |
| [`segment_display/`](segment_display/) | `segment_display.be` (shared), `tm1637.be`, `tm1640.be`, `tm1650.be`, `max7219.be`, `max7219_matrix.be` | Free GPIOs, I2C, or for the MAX7219 also an `spi` device; see the [display README](../../src/app/drivers/display/README.md) |

A driver file only defines classes; `autoexec.be` creates and registers them. Upload the file and
load it first, or build its classes in with a personal environment's
[`solidify`](../../user_config/README.md#built-in-berry-drivers) list and skip the `load()`:

```berry
load("ov2640.be")            # not needed when built in
cam.register(OV2640())
```

Each file's header shows its own lines. A camera ISP tuning is uploaded as `/isp.json`. A
personal environment's [`filesystem`](../../user_config/README.md#files-in-the-factory-filesystem)
list can ship drivers, tunings and an own `autoexec.be` with the factory flash instead.

## Writing a driver

- Only classes and comments stand at the top level. Imports go inside the methods that use them,
  and the instance, `cam.register` or `newmota.add_cmd` belong to `autoexec.be`.
- `#@ solidify:<Class>` marks every class of the file, `#@ requires:<USE_FEATURE>[,...]` the
  features it needs; the build checks both.
- A class may extend a class of another driver file, which is then listed before it.
- The build compiles in strict mode: a local may not take a built-in's name, such as `size`.

### Sensor drivers

A sensor driver publishes through the [`sensor` module](../../src/app/services/berry/modules/sensor/README.md)
and is registered with `newmota.add_driver()`:

```berry
# app.be, loaded after the driver files
var pms = Pms5003(6, 7)          # the sensor's TX on GPIO6, its RX on GPIO7
newmota.add_driver(pms)
```

An extension's `unload()` calls `pms.deinit()`, which frees the port and the sensor. Rules for a
new one, with `ads1115.be`, `pms5003.be` and `max31855.be` as models:

- The constructor takes the wiring first, then the sensor's name, then settings of the device. The
  name defaults to Tasmota's, and a second device of the kind needs another one.
- Sensor and field names are Tasmota's. A field without a fitting quantity is a `COUNT`.
- Nothing waits: a tick method fetches the last result and starts the next measurement. An I2C chip
  that is missing at the start gets no sensor.
- One map in `self.values` holds all fields and goes to `set()` again and again. A value that could
  not be read is `nil`; a device that falls silent sets all of them to `nil`, since the module
  itself keeps a value for an hour.
- A UART sensor extends `Serial_Sensor`, which keeps the values, drops them after `TIMEOUT` seconds of
  silence and frees port and sensor; `sds011.be` and `hc8.be` are models.
- An I2C sensor extends `I2C_Sensor` and supplies `identify()`, `setup()` and `measure()`, which return
  the time to the next step, or `nil` for a failure: the base then drops the values and sets the chip
  up again once it is back. `mcp9808.be` and `hdc1080.be` are models. `identify()` reads an ID
  before anything is written, where the chip has one. `wire` ignores the claims of native drivers,
  so the header names those that use the same address.
- What happens once, a tag, a code or a finger, is an event and not a value. `Serial_Reader` publishes
  it as Tasmota does and calls `on_read`, which a script sets.
- What changes a device for good, such as a calibration, is a method or a command and never runs at
  the start. Commands a driver adds are removed in `deinit()`.
- An answer is checked before use: a checksum, or a register that differs after a reset of the chip.
  `self.wire.read(addr, reg, size)` gives `nil` when the chip does not answer, while `read16()` and
  the other wide reads of `I2C_Driver` raise.
- A model with other constants is a small subclass that overrides the static ones (`Pms3003`).
- A tick method returns nothing, because `true` keeps the event from the drivers after it.
- Berry miscompiles `a[b[i]] = (x + 1) - 2`: compute the value first, then assign it. It also gives
  `a` a wrong value in `var a = (x + 1) * (y + 2)` when `var b = a` is the next statement.
- The header names the source of the protocol, every constant without one, and whether the driver
  ran on hardware.
