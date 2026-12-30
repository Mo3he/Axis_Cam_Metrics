# Metrics ACAP for Axis Cameras

[![Release](https://img.shields.io/github/v/release/Mo3he/Axis_Cam_Metrics?style=flat)](https://github.com/Mo3he/Axis_Cam_Metrics/releases)
[![Build](https://github.com/Mo3he/Axis_Cam_Metrics/actions/workflows/build.yml/badge.svg)](https://github.com/Mo3he/Axis_Cam_Metrics/actions/workflows/build.yml)
[![License](https://img.shields.io/github/license/Mo3he/Axis_Cam_Metrics?style=flat)](LICENSE)
[![Super-Linter](https://github.com/Mo3he/Axis_Cam_Metrics/actions/workflows/super-linter.yml/badge.svg)](https://github.com/Mo3he/Axis_Cam_Metrics/actions/workflows/super-linter.yml)
[![Sponsor](https://img.shields.io/badge/Sponsor%20My%20Work-EA4AAA?style=flat&logo=github&logoColor=white)](https://github.com/sponsors/Mo3he)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=flat&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/mo3he)

Real-time device metrics dashboard for AXIS cameras and recorders, with REST, Prometheus and MQTT export

<img width="1944" height="1281" alt="Screenshot 2026-08-31 at 10 27 33" src="https://github.com/user-attachments/assets/5b978250-0965-479f-aa55-c434be6d8063" />

**[Visit the Homepage](https://mo3he.github.io/Axis_Cam_Metrics/)**

-----
> **Disclaimer:** Independent, community-developed ACAP package. Not an official
> Axis product and not affiliated with, endorsed by, or supported by Axis
> Communications AB. Use at your own risk.

## Overview

A self-contained metrics dashboard that runs on the device it monitors. It
samples the kernel directly (`/proc`, `/sys`) once a second, keeps a tiered
history, and serves both a chart UI and a read-only JSON API through the
device's own authenticated reverse proxy.

- **Discovers what the device has.** CPU cores, thermal zones, network
  interfaces, block devices and mounted filesystems are enumerated at startup,
  so the same package renders correctly on a camera with an SD card and image
  sensor thermals and on a recorder with a SATA disk and eight PoE port VLANs.
  A few readings with no kernel equivalent, such as named temperature sensors,
  fan speed, per-port PoE and the device's own power draw, come from VAPIX using
  a service account the device issues over D-Bus, so no credentials are stored.
- **Charts over 5m, 15m, 30m, 1h, 6h, 24h, 7d and 30d**, backed by three ring
  buffers (1s, 15s and 5min resolution) that are sized against the device's RAM
  and written to an SD card or disk so they survive a reboot.
- **No extra ports.** Everything is served on loopback and exposed only through
  the reverse proxy, so it inherits the device's authentication.
- **Alerts on any metric**, raised as device events so they can drive the
  camera's own action rules, and mirrored to MQTT.
- **Exports to whatever you already run:** JSON, server-sent events, a
  Prometheus endpoint, MQTT with Home Assistant discovery, and InfluxDB 1.x
  or 2.x.

### Collected metrics

| Group | Examples |
|---|---|
| CPU | total and per-core usage, user/system/iowait/irq/steal split, per-core frequency |
| Memory | used, free, available, buffers, cached, swap, and video memory (the reserved pool used by video, the encoder and analytics: Cmax on ARTPEC, DSP DRAM on Ambarella) |
| Temperature | every thermal zone, plus named sensors such as Optics, ImageSensor and IR where the product reports them |
| Fan and heater | fan speed in rpm and whether the heater is running, where the product reports them ([not temperatures](#fan-speed-and-heater-state)) |
| Network | per-interface throughput, packet rate, errors, drops, link speed, link state |
| Disk | per-device read/write throughput, IOPS and utilisation |
| Storage | per-filesystem total, used, free and usage percent, plus SD card wear and pre-EOL state |
| PoE | per-port power, allocation, class and connection state, with totals against the budget, on devices that supply PoE such as recorders |
| Power | the device's own power draw, plus requested power and the PoE class granted by the switch and over LLDP where the link reports them |
| DLPU | inferences per second (ARTPEC-9) or hardware jobs per second (Ambarella), the number and size of neural network models loaded on the accelerator, and how many clients are connected to larod |
| System | load average, uptime, process counts, context switches, socket counts |

A device with no PoE ports, no power meter, no DLPU or no SD card simply reports
none of those groups; the panels are built from what was found.

#### Fan speed and heater state

Two metrics have a name that starts with `sensor.` but are not temperatures:

| Metric | Value | Prometheus name |
|---|---|---|
| `sensor.fan_rpm` | fan speed in revolutions per minute (rpm), 0 when the fan is off | `axis_sensor_fan_rpm` |
| `sensor.heater` | 1 when the heater is running, 0 when it is not | `axis_sensor_heater` |

Leave both out when a dashboard shows every `sensor.` metric as a temperature.
Otherwise a fan at 3691 rpm looks like 3691 °C. The InfluxDB section has
[queries for Grafana](#temperatures-in-grafana) that do this. Names are
case-sensitive: `sensor.Heater`, which some cameras also have, is a temperature.

#### DLPU rate

The DLPU rate comes from the driver's interrupt counter, and what it counts
depends on the chip:

- **DLPU inferences** (Arm Ethos-N, seen on ARTPEC-9): one per completed
  inference, checked against larod jobs.
- **DLPU jobs** (Ambarella CVflow, seen on CV75): one per hardware job. A single
  image preprocessing job alone makes about three, so this shows load, not
  inferences.

Either rate covers every app at once, so 10/s can mean one model at 10 fps or
two at 5 fps. The **Loaded models** panel (and `data/dlpu`) lists what larod has
loaded, with the device and size of each; image preprocessing backends are
listed but not counted as DLPU models. The DLPU does not expose a busy
percentage to apps, so none is reported. larod is loaded at runtime, so
recorders and other devices without it are unaffected.

Read-only filesystems are skipped: the Axis root filesystem sits at 100% by
design, so charting it would be noise.

## Compatibility

| Package | AXIS OS | Architecture | Status |
|---|---|---|---|
| ACAP 4 | 11.11 - 13 | aarch64 | Supported |
| ACAP 4 | 11.11 - 13 | armv7hf | Supported |

The app runs as the unprivileged `sdk` user. It does not require root access.
Device model, serial and firmware are read from the parameter store rather than
`param.cgi`, so identity also works on OS 13 recorders where `param.cgi` is
absent.

Tested on AXIS OS 11.11, 12.11 and 13.

## Installation

Download the EAP matching the device architecture from the
[Releases page](https://github.com/Mo3he/Axis_Cam_Metrics/releases), then:

1. Open the device web interface.
2. Go to **Apps -> Add app**.
3. Upload the EAP and start the app.
4. Open the app to see the dashboard.

The settings page tells when there is a newer version. For that, the browser that
shows the page (not the camera) asks GitHub for the newest release, at most once a day
and when you press *Check for updates*. GitHub then sees your browser's IP address
and the camera's address as you typed it (`Origin`, for example `http://192.168.1.50`).

## Configuration

Settings are stored in the device's parameter store and are available from
**Apps -> Metrics Dashboard -> Settings**.

| Parameter | Default | Description |
|---|---|---|
| `SampleInterval` | `1` | Seconds between samples, 1 to 10. A slower interval up to 6 s keeps the 30 minute window with fewer samples and less memory. Above 6 s the window grows, because at least 300 samples are kept. Takes effect immediately; the window refills at the new rate. |
| `MqttEnabled` | `no` | Publish metrics to an MQTT broker. |
| `MqttHost` | empty | Broker hostname or address. |
| `MqttPort` | `1883` | Broker port. Defaults to 8883 when TLS is on and the port is unset. |
| `MqttTls` | `no` | Connect with TLS. The broker's certificate is checked, see [TLS and private CAs](#tls-and-private-cas). |
| `MqttTlsAllowUntrusted` | `no` | Accept any broker certificate, see [Allow untrusted certificate](#allow-untrusted-certificate). |
| `MqttUsername` | empty | Broker username. |
| `MqttPassword` | empty | Broker password. Stored write-only. |
| `MqttTopicPrefix` | empty | Defaults to `axis/<serial>/metrics`. |
| `MqttInterval` | `30` | Seconds between state publishes. |
| `MqttDiscovery` | `yes` | Publish Home Assistant discovery configs. |
| `MqttDiscoveryAll` | `no` | Publish a config for every metric instead of a curated subset. |
| `InfluxEnabled` | `no` | Write metrics to InfluxDB. |
| `InfluxVersion` | `v2` | `v1` for 1.x, `v2` for 2.x. Selects the endpoint and the authentication. |
| `InfluxUrl` | empty | Server URL, for example `http://influx.example.com:8086`. With `https://` the certificate is checked, see [TLS and private CAs](#tls-and-private-cas). |
| `InfluxTlsAllowUntrusted` | `no` | Accept any server certificate, see [Allow untrusted certificate](#allow-untrusted-certificate). |
| `InfluxDatabase` | empty | Bucket on 2.x, database on 1.x. |
| `InfluxOrg` | empty | Organisation. 2.x only. |
| `InfluxToken` | empty | API token. 2.x only. Stored write-only. |
| `InfluxUsername` | empty | Username. 1.x only, optional. |
| `InfluxPassword` | empty | Password. 1.x only. Stored write-only. |
| `InfluxMeasurement` | `axis_metrics` | Measurement name to write into. |
| `InfluxInterval` | `30` | Seconds between writes. |

Alert rules, the metrics to display and transmit, and the theme are all set from
the dashboard rather than the parameter store.

## TLS and private CAs

For MQTT with TLS and for InfluxDB with `https://`, the app accepts a server
whose certificate was signed by a CA that comes with AXIS OS, or by a CA that
you added to the camera under **System -> Security**. The four Axis device ID
CAs in the camera's list are left out. The certificate must also be valid for
the address in the settings.

A self-signed server certificate works too: add the certificate itself to the
camera. It must be marked as a CA (`CA:TRUE`), as `openssl req -x509` does by
default; the camera refuses to add one without that mark.

The app reads the camera's list when a connection is set up, then every
5 minutes, and every minute while a connection doesn't work. After you remove
a CA from the camera, a connection that is already open stays open; the next
one is refused. If the list can't be read, the app uses the last copy.

### Allow untrusted certificate

Some servers have a certificate that can't pass this check, for example one that
the server made itself, without the mark `CA:TRUE` or without its address. For
such a server, turn on **Allow untrusted certificate** in the settings. MQTT and
InfluxDB each have their own option, and both are off by default.

The connection is then still encrypted, but the app checks neither the CA nor
the address. Another device on the network could pretend to be the server and
read the login and the data, so add a CA to the camera instead where you can.

## MQTT

With MQTT enabled the app publishes:

| Topic | Payload |
|---|---|
| `<prefix>/status` | `online` or `offline`, retained. Set as the last will, and retracted on a clean shutdown. |
| `<prefix>/state` | Retained JSON object of every current metric, keyed by id. |

The client is Eclipse Paho, linked statically: AXIS OS 12 ships `libpaho` but
OS 13 does not, and recorders have no device MQTT client API at all, so neither
can be relied on. TLS uses the device's own OpenSSL 3.

### Home Assistant

Discovery configs are published to `homeassistant/sensor/<serial>_<metric>/config`,
grouped under one device per camera, with the availability topic wired up so
entities go unavailable when the device does.

By default only the metrics worth putting on a dashboard or alerting on become
entities, which is around 17 on a camera:

| Included | Deliberately not included |
|---|---|
| CPU usage, memory usage and used, load average, uptime | `mem.total` and other constants |
| Named sensors: CPU, Optics, ImageSensor, IR, heater, fan | The raw kernel thermal zones, unless a device reports no named sensors |
| Usage of removable storage (SD card, disk) | `/mnt/flash` and `/mnt/persistent`, which barely move and cannot be acted on |
| SD card wear and pre-EOL state | |
| PoE total and budget, the device's own power draw, video memory usage and the DLPU rate | Per-port PoE power, which is 32 entities on an eight-port recorder |
| Throughput of real interfaces | VLAN sub-interfaces such as `eth1_3` |

`MqttDiscoveryAll` publishes every metric instead. Changing either discovery
setting, or which metrics are transmitted, republishes immediately rather than
waiting for a reconnect.

Discovery configs are retained, so a config this device published before but no
longer wants is withdrawn with an empty payload. Without that, a metric dropped
by an upgrade or a removed SD card would leave a dead entity in Home Assistant
forever.

Values are always published in base units, so a size is bytes and a rate is
bytes per second. A unit that changed with magnitude would break arithmetic and
split a history graph at the crossover point. The discovery config carries
`suggested_unit_of_measurement`, so Home Assistant displays GB for filesystems,
MB for memory and MB/s for throughput while still storing the raw value.

Home Assistant only applies a suggested unit when it first creates an entity.
Sensors created by an earlier version keep showing bytes; change the unit in the
entity's settings, or delete the device and let discovery recreate it.

A password is only sent when a username is set too. MQTT forbids a password on
its own, and a broker answers one with a protocol-level disconnect that is
indistinguishable from an unreachable host.

## InfluxDB

The app can push to InfluxDB as well, in either dialect:

| Version | Endpoint | Authentication |
|---|---|---|
| 2.x | `<url>/api/v2/write?org=&bucket=` | `Authorization: Token <token>` |
| 1.x | `<url>/write?db=` | optional username and password |

Everything lands in one measurement (`axis_metrics` by default), one field per
metric id, tagged with the device serial and model. Only metrics enabled for
transmit are sent. InfluxDB gets the values without units: `data/meta` lists the
unit of every metric, and `sensor.fan_rpm` and `sensor.heater` are
[not temperatures](#fan-speed-and-heater-state).

```text
axis_metrics,device=B8A44F123456,model=AXIS\ P3288-LV cpu.usage=23.15,mem.used=525074400 1788163510
```

### Temperatures in Grafana

These queries show every named temperature sensor, without the fan speed and the
heater state. Change `axis_metrics` if you set another measurement, and `cams` to
the name of your bucket.

InfluxDB 2.x (Flux):

```text
from(bucket: "cams")
  |> range(start: v.timeRangeStart, stop: v.timeRangeStop)
  |> filter(fn: (r) => r._measurement == "axis_metrics")
  |> filter(fn: (r) => r._field =~ /^sensor\./)
  |> filter(fn: (r) => r._field != "sensor.fan_rpm" and r._field != "sensor.heater")
  |> aggregateWindow(every: v.windowPeriod, fn: mean, createEmpty: false)
```

InfluxDB 1.x (InfluxQL):

```sql
SELECT mean(/^sensor\.[^fh]/) FROM "axis_metrics"
WHERE $timeFilter GROUP BY time($__interval), "device" fill(none)
```

InfluxQL can't leave out single names here, so `[^fh]` skips every name that
starts with a small `f` or `h`. The temperature sensors start with a capital
letter on the devices we have seen.

The write runs on a worker thread, because a broker or database that stops
answering would otherwise block the sampler and with it the whole dashboard. The
queue holds a single payload: metrics are a live view, so a stale sample is
dropped in favour of the next one rather than building a backlog.

The settings page reads and writes through the app's own endpoint at
`/local/Metrics/api/settings`, served by the app itself and reachable only
through the device's authenticated reverse proxy. Nothing depends on
`/axis-cgi/param.cgi`, which recorder, NVR, and access-control class devices do
not expose, so settings persist on every device class.

## API

All endpoints are read-only, served under `/local/Metrics/data/` and require at
least `viewer` access.

| Endpoint | Returns |
|---|---|
| `meta` | Device identity, store layout, and every metric's id, label, unit and group |
| `current` | The latest sample as an id to value map |
| `series?window=<seconds>&metrics=<id,id,...>` | History for the named metrics, with a shared timestamp array |
| `processes?limit=<n>` | Top processes by CPU, with pid, name, CPU share and resident memory |
| `dlpu` | Models larod has loaded, each with name, device, size in bytes and `accelerator` (true for neural networks on the DLPU, false for CPU and image preprocessing backends); `available` is false where larod is absent |
| `stream` | Server-sent events, one `data:` frame per sample |
| `prometheus` | Prometheus text exposition format |
| `health` | Liveness, metric count, sample count, memory use and the MQTT and InfluxDB connection states |

The tier is chosen from the requested window, so a 30 day request is answered
from the 5-minute buffer rather than by returning millions of points.

```sh
curl -k --anyauth -u user:password \
  'https://<device>/local/Metrics/data/series?window=3600&metrics=cpu.usage,mem.usage'
```

### Scraping with Prometheus

The endpoints sit behind the device's own reverse proxy, which authenticates
every request before the app sees it. HTTP basic auth is accepted, so Prometheus
needs no special handling:

```yaml
scrape_configs:
  - job_name: axis
    scheme: https
    tls_config: { insecure_skip_verify: true }
    basic_auth: { username: metrics, password: <password> }
    metrics_path: /local/Metrics/data/prometheus
    static_configs:
      - targets: ['192.168.0.10']
```

Create a dedicated device account with the **viewer** role for this. Viewer is
enough to read `data/...` and cannot reach `api/...`, so a scraper credential
cannot change any setting. Revoke it by deleting the account.

## History and persistence

Every tier is written to its own fixed-size circular file on the SD card or
disk, so all ranges up to 30 days survive a restart or reboot.

| File | Interval | Span |
|---|---|---|
| `history-fine.bin` | sample interval, 1s by default | 30 minutes |
| `history-medium.bin` | 15s | 12 hours |
| `history.bin` | 5 minutes | 30 days |

On a device with little RAM, the history is capped at 1.5% of RAM and the
spans shrink to fit. The 30 day tier can drop to 2 days.

The index in each file header is flushed periodically rather than on every
sample, because rewriting a 4 KB header once a second would cost far more wear
than the sample itself. On start the app therefore reads every record and
restores them in time order rather than trusting the index, so an unclean
shutdown loses nothing that reached the card.

It is deliberately never written to flash. A recorder has around 144 MB free on
`/mnt/flash`, and that wear belongs on removable storage. If the device has no
card or disk, history stays in memory, `meta` reports `persisted: false`, and the
dashboard shows a banner on the long ranges.

The app gets its storage from AXIS OS (the axstorage API): its own folder,
`areas/<disk>/Metrics`, on the largest writable storage: an SD card, a
network share, or a recorder's internal disk (`HDD_DISK` on an AXIS S3008). At
start it waits up to 10 seconds for AXIS OS to set up every storage, so history
opens on the largest one, and keeps using that one while it is there. Storage
is often not mounted yet when an ACAP starts at boot; the app starts using it
as soon as AXIS OS reports it ready, and looks for newly added storage every
30 seconds. Before AXIS OS unmounts or formats it (from the web interface, or
when the card is removed) it tells the app, which closes its history there and
lets go, so the unmount goes ahead; history then stays in memory until the
storage is back. On a device whose AXIS OS lists no storage at all, the app
falls back to the largest writable disk under `/var/spool/storage`. If a filesystem appears
after startup, the metric set is rediscovered as well, which is what gives a
recorder's disk its usage metrics and its own storage alert rule.

Samples are remapped by metric id when loaded, so adding an interface or
inserting an SD card does not invalidate the saved history.

Versions before 0.1.11 kept history in `Metrics` at the root of the card or
disk. The app moves those files into its folder the first time it starts.

AXIS OS gives an app a new user each time it is installed and can reuse an old
one for a different app, so a history file left by an earlier install may be
unreadable. The app then renames it to `<file>.stale-<time>` and starts a new
history, rather than staying in memory only. The old file can be deleted.

## Choosing metrics

Two independent switches per metric, both on the settings page:

- **Display** decides what the dashboard charts.
- **Transmit** decides what leaves the device over MQTT, including which Home
  Assistant entities are created.

They are deliberately separate: a recorder with eight cameras can chart a
readable handful locally while publishing only what a broker needs, or collect
everything for Prometheus while keeping the page uncluttered.

Nothing is ever stopped from being collected. Every metric stays in `current`,
`series` and the Prometheus endpoint regardless, so a scraper is unaffected by a
display choice. The selection stores the *disabled* ids, so a metric that
appears after a firmware or app upgrade is on by default rather than silently
missing.

| Endpoint | Purpose |
|---|---|
| `api/metrics` | POST `scope=display\|transmit` and `disabled=<id,id,...>` |

## Appearance

The dashboard follows the system light or dark preference by default. The theme
button in the header switches between light and dark, and the choice is stored per
browser rather than on the device, so it does not change what other operators
see. It needs no admin rights, unlike the Settings page.

## Top processes

The dashboard lists the busiest processes with their pid, CPU share and resident
memory, refreshed every ten seconds. CPU is reported as a share of the whole
device, matching `cpu.usage`, so a process cannot read 53% on a device the rest
of the page calls 27% busy.

A percentage only exists as a difference between two readings, so a process that
has appeared since the last scan reports zero rather than a misleading spike.

## Alerts

Each rule watches one metric and fires once the condition has held for its
duration, so a single noisy sample cannot raise an alarm. Firing and clearing
are published three ways:

- As **stateful Axis events** under `CameraApplicationPlatform/Metrics/<rule>`,
  so they appear in the device's own action rules next to motion and tampering
  and can trigger a recording or notification with no involvement from this app.
  The camera shows them with the app's name in front, for example
  "Metrics: CPU usage high".
- As a retained MQTT message on `<prefix>/alert/<rule>`.
- To the system log.

Disabling or deleting a rule that is firing clears it first. Deleting a rule
also removes its retained MQTT message.

A default set is created on first run and kept in step with the code and the
device: CPU usage, memory usage, temperature, and one rule per mounted
filesystem. Rules for metrics a product does not report are skipped, and
built-ins that no longer apply are dropped on upgrade. Built-ins can be disabled
or retuned but not deleted, so a product's default cover cannot be lost by
accident.

The settings page edits all of this: thresholds, durations, comparison and
enabled state, plus adding and deleting rules of your own against any metric the
device reports. The threshold field shows the metric's unit so a byte rate is
not mistaken for a percentage.

| Endpoint | Purpose |
|---|---|
| `data/alerts` | Every rule with its current value and firing state |
| `api/rules` | POST `action=save` or `action=delete` with the rule fields |

Every POST to `api/` needs the header `X-Metrics-Action`, with any value. Other
websites can't send it, so they can't change settings through the browser of
somebody who is logged in to the device.

Rule ids may use letters, digits, `_` and `-` (up to 47 characters), because
they also name the device event. Other ids are rejected.

```sh
curl -k --anyauth -u user:password -X POST \
  'https://<device>/local/Metrics/api/rules' -H 'X-Metrics-Action: save' \
  --data-urlencode action=save --data-urlencode id=fan_stopped \
  --data-urlencode 'name=Fan stopped' --data-urlencode metric=sensor.fan_rpm \
  --data-urlencode op=below --data-urlencode threshold=100 \
  --data-urlencode duration=60 --data-urlencode enabled=yes
```

## Ports & security

- The app opens no ports on the device's external interfaces.
- The HTTP server binds `127.0.0.1:2207` (full API) and `127.0.0.1:2209`
  (read-only), both reachable only through the device's authenticated reverse
  proxy.
- `api/...` requires `admin`. `data/...` requires `viewer` and is served from
  the read-only port, which refuses settings and any request that is not a GET.

## Build from source

Docker or Podman is required; the Axis ACAP Native SDK image does the build.

```sh
./build.sh                 # aarch64 and armv7hf into ./releases
ARCHES=aarch64 ./build.sh  # a single architecture
```

## Tests

```sh
sh tests/run.sh                                   # unit tests, no device needed
ACAP_PASSWORD=... sh tests/smoke.sh <device> <user>  # every endpoint on a device
```

The unit tests cover tier downsampling, the window-to-tier mapping and resizing
the fine tier when the sample interval changes, which are the places a bug
produces plausible but wrong numbers instead of a crash.
The smoke test asks for every metric in one series request and checks the array
lengths line up, which is what catches truncation and encoding faults in the
request path. It reads the password from the environment so it never lands in
shell history.

## Links

- Releases: <https://github.com/Mo3he/Axis_Cam_Metrics/releases>
- Issues: <https://github.com/Mo3he/Axis_Cam_Metrics/issues>
- ACAP documentation: <https://developer.axis.com/acap/>
- Axis Communications: <https://www.axis.com/>

## License

The packaging and app code in this repository is licensed under BSD 3-Clause
(see [LICENSE](LICENSE)). Bundled upstream components are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
