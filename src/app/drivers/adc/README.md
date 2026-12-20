# Analog inputs

`USE_ADC` (on for Standard and Extended) builds Tasmota's analog GPIO functions
(`analog_inputs.h`) and the sampling owner below. `USE_ENERGY_ANALOG` also selects it.

## Functions

Up to eight pins take one of these functions; the pin picker offers them on pins with ADC.
Values appear under `ANALOG` in StatusSNS, MQTT SENSOR and on Home, numbered by the function's
index. They use Tasmota's scale of 0..4095 for 0..3.3 V on every platform.

| Function | Value | Parameters (defaults) |
| --- | --- | --- |
| ADC Input | `A1` | low, high, margin, direct mode (`0,4095,5,0`) |
| ADC Temp | `Temperature1` | bridge resistor, NTC resistance, beta, NTC to 3.3 V (`32000,10000,3350,0`) |
| ADC Light | `Illuminance1` | bridge resistor, lux scalar, lux exponent (`10000,12518931,-1.405,0`) |
| ADC Button, Button_i | button events | threshold (`511`) |
| ADC Range | `Range1`, decimals by `FreqRes` | low, high, value at low, value at high (`0,4095,0,100`) |
| ADC CT Power | `CTEnergy1` with `Energy`, `Power`, `Voltage`, `Current` | zero point or `0` for peak to peak, amperes per count x 100000, volts / 1000, least amperes (`0,2146,0.23,0`) |
| ADC Joystick | `Joy1` | threshold (`1465`) |
| ADC pH | `pH1` | pH and count of two solutions (`4,282,9.18,435`) |
| ADC MQ | `MQ2_1` in ppm, one-minute mean | type, regression a and b, clean-air ratio (`2,574.25,-2.22,15`) |
| ADC Voltage, Current | `Voltage1`, `Current1` | low, high, value at low, value at high (`0,4095,0,3.3`) |

`AdcGpio<gpio> <parameters>` sets the parameters of one pin; `AdcParam<x> 1,<parameters>` does the
same for the x-th analog pin, counted from GPIO0. `1` alone restores the defaults, and no value
shows the parameters. An MQ type of 2, 4, 7 or 131 followed by `0,0,0` takes that sensor's
regression values. CT Power parameters starting with `1`, as in `1,2146,0.23`, use `0` and clear
the energy of every CT input, which counts from startup. The commands exist only while an analog
pin is configured. Parameters are kept per pin and function in `/.newmota/adc.a` and `/.newmota/adc.b`, created at the first start with an analog
pin and then written only by these commands; a write drops the parameters of pins no longer used.

An ADC Button is pressed at or below its threshold, an ADC Button_i at or above it. Both behave
like GPIO buttons of the same number. An ADC Input with direct mode above 0 moves the light
instead of showing a value, with Tasmota's commands: `Dimmer0`, or `Dimmer3` without fading in mode
3. With `SetOption37 128` and more than one such input, input 1 moves `Dimmer1` (RGB) and the others
`Dimmer2` (white); with `SetOption68 1`, each input moves its `Channel<x>`. In these two cases mode
3 is the same as mode 1. The light stays as it is until the input moves after startup.

With `USE_ENERGY_ANALOG` and no other meter, ADC Voltage 1 and ADC Current 1 together select the
[energy meter](../energy/README.md), which then owns these pins; `AdcParam` does not count them and
`EnergyConfig` sets their parameters. No function is tested on hardware yet.

`SensorDriver ANALOG 0` turns all these functions off, buttons and direct mode included, and frees
their pins and the ADC, also after a restart. On ESP chips the ULP coprocessor can then use ADC1.
`AdcParam` and `AdcGpio` still work. `SensorDriver ANALOG 1` opens the pins again, which fails with a
log message while the ULP has ADC1; it keeps ADC1 until a restart. The energy meter's pins are not
affected and keep the ADC.

## Sampling

The portable API is `adc_service.h`, with native conversions behind `newmota/platform/adc.h`.

The owner reserves each physical pin with a generation-safe `adc` runtime token.
There are 16 configured input slots across all clients; the energy provider and the
functions above can each use at most eight. Configured GPIO/console/display/serial
reservations remain exclusive. Only configured inputs are sampled; energy drivers allocate no unconfigured
instances. Call `poll(now)` from the application task. One conversion is outstanding
at a time, with round-robin scheduling and at least 1 ms between conversion starts.
A burst input (CT Power) instead takes one whole window per second without the other inputs in
between: 32 ms, more than a mains period, when the loop makes its 1 ms passes.
Native SDKs may synchronously perform a bounded single conversion (ESP-IDF) or
report busy until ready (the other families); no 32-sample wait runs in the loop.
Beken's SDK FIFO/open/close routines and Bouffalo's initial ADC trim retain their
native SDK timing behavior; the 10-ms application deadline cannot interrupt a
stuck SDK call.

A completed snapshot contains floor-mean millivolts and raw counts over 32 samples,
completion time, sequence, errors and reference provenance. Conversions exceeding
10 ms are cancelled; partial windows exceeding two seconds are discarded. Failed
conversion/cleanup invalidates the window. Unconfirmed cleanup quarantines the
slot and retains the pin, including across failed driver construction. Cancelling
a client never releases another client's pin or conversion. Snapshot validity
means a complete window; callers must check its timestamp for their freshness policy.
The current owner supports external single-ended inputs; differential/internal
battery/temperature inputs, DMA streaming and custom attenuation are not exposed.

| Family | Native route and reference |
| --- | --- |
| ESP-IDF | SDK `adc_oneshot_io_to_channel` resolves each chip's actual pads, one retained handle per ADC unit, default native bit width and 12-dB attenuation. SDK curve/line calibration is used when available; unsupported calibration falls back to nominal 3300-mV full scale and is labeled `nominal`. Other creation/conversion errors fail explicitly. SDK calibration may itself use a default reference when eFuse data is absent. ESP32 ADC2/Wi-Fi arbitration and C3 ADC2 errata remain native SDK restrictions. |
| Beken BK7231N | SDK channels 1..6 on GPIO26/24/23/28/22/21. The shared SARADC busy flag arbitrates with SDK consumers; IRQ-updated completion is read under the native interrupt lock, then the descriptor is closed before reuse. SDK `saradc_format_data` and `saradc_calculate` supply millivolts. |
| Beken BK7238 | SDK channels 1..6 on GPIO26/24/20/28/1/10, with native accuracy adjustment and `saradc_calculate`. Board routing/reservations can expose fewer pads. |
| Bouffalo BL602 | External CH0/1/2/3/4/5/7/9/10/11 on GPIO12/4/14/13/5/6/9/10/11/15 (CH6/8 reserved aliases), 16-bit conversions with 3.2-V reference, SDK trim/result conversion. FIFO readiness is polled without waiting. GPIO12's optional external-reference role is not enabled. |
| Bouffalo BL616/BL618 | External CH0..10 on GPIO20/19/2/3/14/13/12/10/1/0/27, as in the SDK's `bl616dk` board file; conversion as on BL602. BL618DG has no route. |
| AmebaD | PB4..PB7 are channels 0..3, PB1..PB3 channels 4..6 (native pin numbers 36..39 and 33..35). SDK calibration converts FIFO results to millivolts. ADC trigger/FIFO state is shared by the one application owner. |
| Pico SDK | RP2040/RP2350A GPIO26..29; RP2350B GPIO40..47. Board topology can reserve more pins. Pico W/2 W GPIO29 is excluded because it is also the SDK Wi-Fi clock/VSYS pad. Reference is nominal 3300 mV, not factory-calibrated. |

`Reference=sdk` identifies SDK conversion/trim, not a measured accuracy guarantee.
Native input voltage ranges, reference rails, package bonds and external dividers
must be checked for the actual chip/board; the provider's 3300-mV normalization does
not make every physical ADC tolerate or measure 3.3 V. Controller handles are shared
within this owner, not with unrelated native code that reconfigures ADC hardware.
Build/selection evidence is not hardware qualification.

BL602 route mapping follows the module vendor’s [ADC channel table](https://docs.ai-thinker.com/en/ai-wb2_devel/basic/adc.html).
