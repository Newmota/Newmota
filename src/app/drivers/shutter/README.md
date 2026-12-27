# Shutters

`USE_SHUTTER` moves roller shutters, blinds and garage doors on relays, a stepper motor or a
servo. It follows Tasmota's ESP32 driver `xdrv_27_esp32_shutter` on every platform. It is on for
Standard and Extended builds and off for Compact ones. The stepper also needs `USE_COUNTER` and
`USE_PWM`, the servo `USE_PWM`. No part of it has run on hardware yet.

## Setup

```text
SetOption80 1
Interlock 1,2
Interlock ON
ShutterRelay1 1
ShutterOpenDuration1 25
ShutterCloseDuration1 23
```

`SetOption80 1` works at once and allocates nothing by itself. The first Shutter command, or a
restart, loads the stored settings; shutter 1 starts on relay 1. `SetOption80 0` stops and saves
the shutters and frees their memory. Set the durations with the shutter closed, or name the
position with `ShutterSetClose` first.

`ShutterRelay<n>` names the first of two consecutive relays, 0 for none. Up to 16 shutters work,
the first one without a relay ends the list. The driver owns both relays of each.

| `ShutterMode` | First relay | Second relay | Position from |
| --- | --- | --- | --- |
| 1 | Up | Down; both must be in one `Interlock` group | Time |
| 2 | Motor | Direction, set 100 ms before the motor | Time |
| 3 | Motor; each start reverses the direction | Not used | Time |
| 4 | Motor enable | Direction | Pulses of `PWM<n>`, wired back to `Counter<n>`; four shutters |
| 5 | Motor enable | Direction | The duty of `PWM<n>` |
| 7 | Mode 1 when the relays are in an `Interlock` group, otherwise mode 2 | | |

The mode applies to all shutters. In mode 1 without `Interlock`, and in modes 4 and 5 without
their pins, the shutters stay off with an error in the log. In modes 1 to 3, `PulseTime` on
either relay selects pulse motors: one pulse starts, the next one stops.

## Commands

A bare index means shutter 1, index 0 all shutters. Positions are percent open.

Input is read as Tasmota reads it. Text without a number counts as 0 in a position of three or
more characters, a duration or a list, so `ShutterPosition abc` closes the shutter. A value that a
setting does not take changes nothing, and the reply shows the present one. `ShutterCalibration`
ends at the first value that does not rise; the rest keep their values from the last
`ShutterCalibration` for any shutter, at first 30, 50, 70, 90 and 100. `ShutterMode` 6 and 8, and 4
and 5 without `USE_COUNTER` or `USE_PWM`, are errors.

| Command | Effect |
| --- | --- |
| `ShutterOpen`, `ShutterClose`, `ShutterStop` | Move or stop; the shutter may also be the payload |
| `ShutterToggle`, `ShutterToggleDir` | To the other end, by position or by the last direction |
| `ShutterStopOpen`, `ShutterStopClose`, `ShutterStopToggle`, `ShutterStopToggleDir`, `ShutterStopPosition` | Stop when moving, otherwise the command without `Stop` |
| `ShutterPosition 0..100[,<tilt>]` | Also `Open`, `Up`, `Close`, `Down`, `Stop`, `StopOpen`, `StopClose`, `Toggle`, `ToggleDir` |
| `ShutterChange -100..100` | Moves the target by a difference |
| `ShutterTilt <angle>\|open\|close`, `ShutterTiltChange <angle>` | Turn the slats |
| `ShutterSetPosition 0..100`, `ShutterSetClose`, `ShutterSetOpen` | Name the present position without a move |
| `ShutterOpenDuration`, `ShutterCloseDuration` | Seconds with one decimal |
| `ShutterMotorDelay <seconds>` | Seconds the motor needs to start, in steps of 0.05; the ramp of modes 4 and 5 |
| `ShutterMotorStop 0..5000` | Pause in ms between a stop and the next start; 0 or more than 5000 selects 500 |
| `ShutterSetHalfway 0..100`, `ShutterCalibration <30> <50> <70> <90> <100>` | Correct a position that is not linear in time; the five values are the opening measured at these percent |
| `ShutterTiltConfig <min> <max> <duration> <open> <closed>` | Slat angles, and the time from min to max in steps of 50 ms; duration 0 for no slats |
| `ShutterInvert`, `ShutterInvertWebButtons`, `ShutterLock` | 0 or 1 |
| `ShutterOpenEndStopTime`, `ShutterCloseEndStopTime` | 1 runs the motor one second longer at that end |
| `ShutterStopRelay` | 1 sends the stop pulse to the relay after the two of the shutter |
| `ShutterPWMRange <closed> <open>`, `ShutterFrequency 1..20000` | Servo duties 1..1023; full speed of a stepper in pulses per second, also used for the servo |
| `ShutterButton<n> <button> <actions>` | See below |

With `ShutterInvert 1` all shown positions are inverted. As in Tasmota, a number given to
`ShutterPosition` over serial or HTTP is not.

### Buttons

`ShutterButton<shutter> <button> <1 press> <2 presses> <3 presses> <hold> <mqtt 1> <mqtt 2>
<mqtt 3> <mqtt hold> <mqtt all>`. An action is `0..100`, `t` for toggle, `++10` or `--10` for a
difference or `-` for none, and may end in `/<tilt>`. An MQTT field of `1` also sends the position
to the group topic. `up`, `down`, `updown` and `toggle` fill in all four actions; fields after them replace
those from 2 presses on. Other text in an action counts as 0. Button `0` frees all buttons of the
shutter. A release stops a moving shutter. Five to seven presses of both buttons
together, or of the only button of a shutter, run [`WifiConfig 2`](../../services/network/README.md#saved-networks-and-wificonfig)
unless `SetOption1 1` is set. While a button is assigned,
`SetOption73` stays on, as in Tasmota.

`Power` on a shutter relay, from a switch or any other source, becomes a move: on starts in that
relay's direction, off stops. As in Tasmota, `ShutterLock` does not block it.

## Reports

- `{"Shutter1":{"Position":40,"Direction":1,"Target":100,"Tilt":0}}` on `stat/<topic>/RESULT` every
  second of a move and at its end, in `Status 10` and in `tele/<topic>/SENSOR`.
- `stat/<topic>/SHUTTER<n>` with the position at the end of a move, retained with `PowerRetain`
  and switched off with `SetOption90`.
- `Status 13` with the settings of each shutter.
- [Home Assistant](../../core/command/README.md#home-assistant-discovery) covers,
  [Matter](../../services/matter/README.md) window coverings, cards on the web page, and the Berry
  driver method [`shutter`](../../README.md#berry-drivers-and-commands).

## Motion

A move is a state machine that the main loop and its idle slices advance, so no command waits.
The main loop does not sleep while a motor runs. The position follows the elapsed milliseconds,
so late work moves the stop, but the position still counts it. Every start waits until
`ShutterMotorStop` has passed since the last stop. A reversal is a stop and a start. In mode 1
the relay of the other direction is switched off before a start, whatever `Interlock` says.
`Power<n> Blink` on a relay of the shutter stops a move. A start ends the blink, and waits for
`ShutterMotorStop` when the blink could drive the motor. Neither applies to pulse motors and garage
doors. A stepper stops with an error in the log when its counter gets no pulse for two seconds.

Shutter relays always start off, and relays that are on when shutters are set up go off. Settings
are saved by the commands that change them. Positions are saved `SaveData` seconds after the last
stop and before a restart or deep sleep, which first stop the motor. A power cut during a move loses
the position. The file is `/.newmota/shutter.a`/`.b`.

Differences from Tasmota are listed in
[TASMOTA_DIFFERENCES.md](../../../../TASMOTA_DIFFERENCES.md#shutters).
