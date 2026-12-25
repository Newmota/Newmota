# Berry sensors

`USE_BERRY_SENSOR` provides the module `sensor`. It is on for Standard and Extended builds with
Berry and off for Compact builds. The values a script sets appear like those of a native sensor:
in MQTT SENSOR and StatusSNS, on the Home page with their 24-hour history, in
`newmota.read_sensors()`, in Home Assistant discovery and in Matter.

```berry
import sensor
var s = sensor.add("SCD41", {"CarbonDioxide": sensor.CO2, "Temperature": sensor.TEMPERATURE})
s.set({"CarbonDioxide": 612, "Temperature": 21.4})
# {"SCD41":{"CarbonDioxide":612,"Temperature":21.4},"TempUnit":"C"}
s.set({"Temperature": nil})   # no valid value: the field is left out
s.remove()

sensor.add("Pool", {"pH": ["", 2], "ORP": ["mV", 1]})   # units of their own
```

| Call | Effect |
| --- | --- |
| `sensor.add(name, {field: quantity, ...})` | Adds a sensor and returns its handle. The field order in the output is that of the Berry map, which is not the written one. In place of the quantity, `[unit, decimals]` gives a field its own unit text, `""` for none, and 0 to 3 decimals. |
| `handle.set({field: value, ...})` | Stores numbers, or `nil` for no valid value. Fields not named keep theirs. |
| `handle.remove()` | Ends the sensor and frees its memory. A second call does nothing. |

Values are set in the first unit below. `SetOption8`, `SetOption24`, `TempOffset`, `HumOffset` and
the resolution commands then apply as for a native sensor, but not to a field with its own unit.
Like every unit, that one shows on the Home page and in Home Assistant, there without a device
class, while SENSOR carries the number alone.

| Quantity | Unit | Quantity | Unit |
| --- | --- | --- | --- |
| `TEMPERATURE` | °C | `VOLTAGE` | V |
| `HUMIDITY` | % | `CURRENT` | A |
| `PRESSURE` | hPa | `POWER` | W |
| `ILLUMINANCE` | lx | `APPARENT_POWER` | VA |
| `CO2` | ppm | `REACTIVE_POWER` | var |
| `VOC`, `VOC_PPB` | µg/m³, ppb | `POWER_FACTOR` | none |
| `AIR_QUALITY` | index | `ENERGY` | kWh |
| `PM` | µg/m³ | `FREQUENCY` | Hz |
| `UV_INDEX` | index | `RESISTANCE` | Ω |
| `IRRADIANCE` | W/m² | `WEIGHT` | kg |
| `MOISTURE` | % | `DISTANCE` | m |
| `CONDUCTIVITY` | µS/cm | `SIGNAL_STRENGTH` | dBm |
| `BATTERY` | % | `COUNT` | none |

- A value not set again for an hour is left out, as for BLE sensors.
- Values keep three decimals and end at ±2147483.
- At most 8 sensors with 32 fields together; names and units have at most 31 bytes. A name in use
  by another sensor raises `value_error`, also when that sensor is native.
- When the 1024-byte SENSOR message is full, Berry sensors are left out one by one after the native
  ones, with a log line. The Home page shows all of them.
- Temperatures do not feed the global temperature.
- Matter takes the fields `Temperature`, `Humidity`, `Pressure` and `Illuminance` that have a value
  when it starts, but none with its own unit. A later one waits for a restart.
- `SensorDriver Berry 0` hides the sensors of all scripts; `set()` stays allowed.
- A sensor stays until `remove()`, also when its handle is gone, so the `unload()` of an
  [extension](../../../../README.md#berry-extensions) calls it.

Each sensor takes one heap block, 44 bytes and 44 more for each field, plus the text of its own
units; without a sensor the module takes none.
[`outdoor_mqtt.be`](../../../../../../examples/sensor/outdoor_mqtt.be) shows another device's values
as a sensor.
