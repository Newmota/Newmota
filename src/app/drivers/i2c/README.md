# I2C devices

`USE_I2C` provides two configured software I2C buses through each platform's GPIO
and microsecond timing adapter. Configure SCL/SDA with the existing hardware
functions. External pull-ups are required. Bus operations are synchronous,
cooperatively serialized and bounded by the platform I2C transfer contract.

With `USE_WEBCAM`, the Template's `WEBCAM_SIOC`/`WEBCAM_SIOD` pins become the first bus that
has no `I2C SCL`/`I2C SDA` pins. That bus enables the weak internal pull-ups, because camera
modules commonly rely on them for SCCB; see the [camera guide](../camera/README.md).

## Slave-address claims

ADE7953 I2C, ADE7880, MCP23008, universal display touch, the optional external RTC
owner and the I2C sensor drivers select `i2c_device_claims.cpp` as a shared dependency.
Like Tasmota's `I2cSetActive`, it keeps one bit per bus and seven-bit address (a 128-bit
map per bus, so every address can be claimed at once), owned by the application task.
Drivers outside the sensor frame hold a two-byte move-only lease; releasing it is
idempotent and empties it, so a second release frees nothing. The implementation is
included once when several participating drivers are selected. SPI-only ADE7953
selections do not include or call it.

The first claim wins. Explicitly configured owners claim first: energy meters, the RTC
and display touch initialize before the sensors scan. Sensor drivers then claim in
registry order, which follows Tasmota's sensor numbering (HTU, Bosch, BH1750, VEML6070, SHT3X,
SGP30, CCS811, SCD30, HIH, DHT12, AHT1X, IAQ, SCD40, SEN5X, SGP4X, SEN6X), except that drivers that identify their
chip come before those that only see an ACK or a register value: INA219 after SHT3X (both use
0x44 and 0x45; Tasmota probes INA219 first), and LM75AD, then TC74, whose check would also accept
an LM75. As in Tasmota, BH1750 takes 0x5C before DHT12 and VEML6070 takes 0x38 before AHT1X;
VEML6070 claims 0x38 and 0x39 together and only when both answer, so an AHT1x at 0x38 next to
another chip at 0x39 (APDS9960, TSL2561) is taken for a VEML6070, as in Tasmota; `SensorDriver
VEML6070 0` frees it. At 0x5A the CCS811, identified by its hardware ID and version registers,
claims before the iAQ-Core, which has no ID and is accepted on a plausible nine-byte read;
`SensorDriver IAQ 0` frees an address it took. At 0x59 one driver serves the SGP40 and SGP41
and tells them apart by feature set, as Tasmota's SGP4X driver; Tasmota's older SGP40 driver,
which probes first and takes either chip, is not ported. After `SensorDriver <name> 0` and a restart, the next driver can claim that driver's
addresses.

An address lease reserves a logical slave, independently of the hardware owner's
SCL/SDA pad claims. Device teardown releases the lease after its protocol work stops.
Two participating drivers cannot open address 0x38 on the same bus, while different
buses and different slave addresses can coexist. Lease ownership does not filter
raw I2C transactions or reserve addresses for unrelated drivers which do not use
this API. Avoid raw Berry/I2C accesses to a slave while its driver is active.

Optional RTC chips use the [generic RTC owner](../rtc/README.md) at their fixed addresses.
It reserves candidate addresses before probing and releases ownership before hardware
initialization in the application lifecycle. Any future bus reinitialization path must
first release its device owners. Selecting the RTC feature asserts the chip type;
an ACK is not unique model identification. Same-address model selections are mutually exclusive.
