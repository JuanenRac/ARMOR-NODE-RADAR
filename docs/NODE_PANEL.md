# The node's web panel

Every node serves its own panel on port 80, from the address it has (or from its own set-up Wi-Fi). It looks like ARMOR-STUDIO
(same colours, the menu on the left), speaks the eight languages of the project, and is embedded in the firmware, so it needs no
Internet and a firmware update updates it too. The panel has run on two real nodes (login, settings, firmware update, live map); it was also exercised against a
stand-in node (`tools/panel_mock.mjs`) in a real browser, and the node side is tested on a computer for its logic.

## First start: set-up

A node that has no user is in **set-up**: it answers only the set-up screen, and it opens a Wi-Fi network of its own,
`ARMOR-SETUP-xxxxxx` (WPA2, never bridged), so a node with no cable can be reached too (join it and open `http://192.168.4.1/`). A node that is set up but has no address 90 seconds after it starts (no cable, no Wi-Fi it can join, no access point of its own) opens the same set-up Wi-Fi again, with the set-up code as its password, so it can always be reached. A fixed address (address, mask, gateway, DNS) can be given for the cable or for the Wi-Fi station.

The first administrator is created with a **set-up code**. The code is either

* the one of the build (`CONFIG_ARMOR_SETUP_CODE`; `tools/provision_node.sh` writes one into the node's secrets file), or
* a random one, made once and kept in flash so that it is the same at every start, shown on the USB console every 15 seconds.

The code is also the password of the set-up Wi-Fi. It opens the panel only while the node has no user; it stays the password of the node's rescue Wi-Fi afterwards. After the administrator is created the node
restarts, which closes the set-up network. The set-up screen also takes a Wi-Fi network for the node to join (optional on a board with a cable: it is how a node is set up on a bench with no cable). To start again, hold the **BOOT** button for 8 seconds in the first 30 seconds after power-up
(it erases the settings and the users), or use *Factory reset* in the panel.

## Many nodes: one image, adopted over the network

The firmware is the same for every board and the **MAC** tells the boards apart: a new node is `armor-` and the last six digits of its MAC. Build the
universal image once (`tools/build_node.sh generic`), flash it to every board by USB-C, and adopt each node from the computer:
`tools/adopt_node.py <address> --id <name> --fleet secrets/fleet.json ...` creates its administrator, gets its identity from the broker and applies the
settings every node shares (Wi-Fi, broker, language). With a fleet secret (`python tools/make_fleet.py`) the set-up code of a board is
HMAC-SHA256(secret, MAC), so no cable is needed; the secret is inside the image, so it protects a fleet against the network and not against someone
holding a board. On a network that is not the node's own, adopt over HTTPS: `tools/adopt_node.py https://<address> --fingerprint <the SHA-256 shown on the Web page> ...`
(`--show-fingerprint` prints the one an address presents); a certificate with another fingerprint is refused before anything is sent.

## Pages

| Page | What it does |
|---|---|
| Overview | node, hardware, date and time (with where the time comes from), flash memory (total, reserved by the partitions, what the two firmware slots hold and which one runs), network, broker and the state of the three radars, refreshed every three seconds; Each card shows its values in green frames that are as wide as their text (they stay on the right and grow to the left, so a long text in any of the eight languages is not squeezed; on a narrow screen the label goes above its frame). |
| Network | only the network: Ethernet or Wi-Fi as the connection; DHCP or a fixed address, mask, gateway, two DNS servers, host name; the node's name and identifier; the web server's mode and the networks that may use the panel |
| Configuration | what is not the network: the time zone and the time server (or, with the server off, the browser's clock); Bluetooth; automatic restart; the security of the node; the configuration file (download and load) |
| Wi-Fi | the node's own access point (name, security, password, channel, hidden, clients, power, width, country, joined to the wire or not) and, for a node without a cable, the Wi-Fi station |
| Broker | the MQTT broker and its backups, user and password, the health and telemetry periods; the light sensor and its pins |
| Radars | per radar: connected, label, RX and TX pin, position and heading, live state; the LD2450 commands and detection zones (kept in the settings and told to the sensor again at every start), and the optional capture of the last radar frames (off by default) to download for `tools/frames_to_fixture.py` |
| Map | the three radars and what they see on one live plan, with buttons to spread them over 360° or 270° |
| Pins | pins mapped as inputs, outputs, PWM or analogue readings, with their live state and a button to switch them |
| Users | up to four users (administrator or read-only viewer), passwords, and "my password" |
| Firmware and log | update from a file, restart, factory reset, and the node's log |

Pausing the pointer over a field, a button or a menu entry shows a short hint in the panel's language. Choosing a language in the panel also stores it in the node's settings.

Settings are edited in a working copy and saved with one bar at the bottom; the node checks every value and answers with the fields
that are wrong. Almost everything applies after a restart (the bar says so and offers it).

## One Wi-Fi network from many nodes

With the access point *joined to the wired network* (the default), the wire and the Wi-Fi of a node are two ports of one bridge, so a
phone or a Wi-Fi sensor gets its address from the same DHCP server as everything else and keeps it when it moves to another node. To make
several nodes look like one network:

1. give them the **same** network name, security and password;
2. leave the channel on *automatic*: each node picks 1, 6 or 11 from its own MAC, so neighbours rarely share a channel;
3. connect all of them to the same switch.

This is not a radio mesh: every node needs its cable, and a node with no cable cannot relay another. The phone decides when to change node,
so a phone may hold on to a distant node longer than a professional system would let it. Each node serves up to ten clients, and the
throughput is that of a small microcontroller (a few megabits): meant for sensors, a phone and configuration, not for a household's
Internet. The clients of the access point are on the same network as the broker, so use WPA2 or WPA3 with a real password.

## From Studio

The node tells the server where its panel is: when it connects to the broker, and every minute, it publishes `armor/node/<id>/info` (its name, firmware, IPv4 address and port; the contract is in ARMOR-COMMON). Studio's Radar menu, *Radar nodes*, then shows a **Panel** link beside each node that has said it. The link opens the node's address, so it works from a computer on the same network as the node (Studio reached from the Internet cannot open a private address). The node's broker identity needs `armor/node/<id>/info` (`add node` grants it; `upgrade-node` adds it to older ones).

## Mapped pins

A pin given a name and a job in the panel becomes a **device of the server** (`armor/device/<node>/<pin>/…`), with no new firmware:

| Job | Reports | Commands |
|---|---|---|
| input | `{"triggered":true}`, or `open`, `on`, `tamper`, debounced; a pull-up or pull-down; inverted if wired to ground | none |
| output | `{"on":true}` (or `locked`) | `ON`, `OFF`, `pulse` or `pulse:1500` (ms; `TOGGLE` is refused from the broker, where a repeated message would flip the output back), or JSON `{"on":true}`; an initial state; **a safe state** to fall back to when the broker has been unreachable for a chosen time |
| PWM | `{"brightness":40}` | a number 0 to 100, `ON`, `OFF`, or `{"level":40}`; up to eight pins and four different frequencies |
| analogue | a canonical field (`battery`, `lux`, `temperature`…) or the raw millivolts (`mv`), `value = mV × scale + offset` | none |

The panel shows the two topics under each pin. In Studio add a device of protocol *wifi* or *wired* with those topics; the state topic
carries a canonical field, so no mapping is needed. The node's broker identity may use `armor/device/<its id>/#`
(`mqtt_identity.sh add node` grants it; `mqtt_identity.sh upgrade-node <id>` adds it to a node created earlier).

The pin table of the board is in `main/core/board_pins.hpp`: GPIO 26 to 32 (flash), 33 to 37 (octal PSRAM), 19 and 20 (USB), 9 to 14
(Ethernet) and 8 (camera) are never offered; 0, 3, 45 and 46 (read while the chip starts) are offered with a warning; 4 to 7 are the
microSD socket. The camera connector shares pins with the header, so a wiring that uses a camera must be checked against the schematic.

## The radars' command channel

The node's TX pins let the panel talk to the LD2450: read its firmware and tracking mode, choose one target or three, detection zones
(report only what is inside, or ignore what is inside), Bluetooth on or off, restart, factory reset. The **report frame** is written from
the manufacturer's manual; the **command channel is not in that manual**. It follows the manufacturer's serial protocol as it is publicly
documented and implemented by community drivers, and it has not been checked against the manufacturer's document nor against a module.
The panel shows the module's last raw answer next to every command, and offers no change of the serial speed. The first thing to do on a
bench is *Read information*: an answer with a version such as `1.02.22062416` confirms the framing.

## Updating the firmware

*Firmware and log → Update* takes the `.bin` of this project (`build/<node>-<board>/armor_radar.bin`, for example `build/generic-s3-eth/armor_radar.bin`; not the merged image in `dist/`). The node
checks the image (its own hash and its project name) before it changes the boot partition, restarts into the new version, and the boot loader
goes back to the previous version by itself if the new one does not bring its panel up and stay up for thirty seconds. The flash holds
two application slots (`partitions.csv`). The *Firmware slots* card of the same page lists both slots with their versions and boots the other one at the next restart (to go back to the previous version, or forward to the one just installed; an administrator, with a confirmation, and never an empty slot or a firmware of another project). The first flash of a board is still USB (`tools\flash.bat`).

*Firmware and log → Search GitHub* installs the newest release of the repository by itself. A release is installed only if it carries, for the node's board, three files:
`armor_radar-<board>.bin` (the application image, not the merged one), `armor_radar-<board>.bin.sha256` (its SHA-256 in hex) and `armor_radar-<board>.bin.sig2` (the signature of a
statement that names the project, the board, the version and the hash). The node downloads the image, hashes it while it comes in and throws it away, without touching the boot
partition, when the hash is not the published one, when the signature does not verify with the maintainer's public key (which is in the firmware), when the version in the image
is not the release's or is not newer than the one that runs, or when the address is not the repository's own release address; a release without those files is not offered. The
upload by hand needs none of it (it is the administrator's own act).

*Firmware and log → Newer version on the server* asks the server's store of firmware packages whether it keeps a version newer than the one that runs for this node's type and board. It is off by default (`firmware_store.check`), it asks only when the button is pressed (never on a timer), over HTTPS to `firmware_store.url`, trusting only the certificate authority kept for the broker (`mqtt.ca_pem`) and carrying the node's token (`firmware_store.token`, sealed like the other secrets and never shown, logged or put in the diagnostic package). It only tells "version X available" (in RAM, also in `firmware_store` of the status): nothing is downloaded or installed from the answer, and a version is offered only when it is strictly newer by the comparison made on the node. Routes: `POST /api/v1/store/check` starts the question, `GET /api/v1/store/check` says how it stands.

## Security notes

* Passwords are stored as PBKDF2-HMAC-SHA256 with a random salt (10 000 rounds); sessions are random tokens in an `HttpOnly`,
  `SameSite=Strict` cookie that ends after 30 minutes without use, and every request that changes something must carry a header a web
  page from another site cannot add. Five wrong passwords from one address lock it for 30 seconds, doubling up to five minutes.
* The panel is served over **HTTP and HTTPS** (a self-signed certificate made on the board, so the browser asks once). Over plain HTTP the
  password crosses the network in clear: use HTTPS on a network you do not trust. The broker connection is plain MQTT unless a CA certificate is embedded (`certs/ca.pem`, `mqtts://`).
* The set-up code appears in the node's log (and so in the panel's log) until the node restarts after set-up; it is useless once a user exists.
* A node with an access point is a way into the network it is joined to. Use a strong Wi-Fi password.
* The random numbers come from the chip's generator; while the radio is on it is a true random source by itself, and the converter's noise source is used only at the first start, before any radio.

## Working on the panel without a board

```bash
node tools/panel_mock.mjs --user admin:adminpass123      # http://127.0.0.1:8090/
```

The stand-in serves the panel from `panel/` and answers `/api/v1` from memory. `tools/pack_panel.py` compresses the panel for the firmware
(`text.js`, the eight languages, is joined in front of `app.js`).

## Health report

About once a minute the node publishes a health report to `armor/health/<node>` (the `node_health` message of ARMOR-COMMON, see its `docs/CONTRACTS.md`): the firmware version and board, how long the node has been up and why it last restarted (`power_on`, `software`, `panic`, a watchdog, `brownout`...), the free heap now and the least it has had, the link it uses (Wi-Fi with its signal in dBm, or the Ethernet cable) and whether it is up, how many times it has connected to the broker since it started, how many tasks are short of stack and the last error line it logged. It is built by `main/node_health.cpp` and `core/node_health.hpp`, which are shared by every node (`ARMOR-COMMON/tools/sync_firmware_base.py` keeps the copies identical); the choices it makes - the words for a reset reason, which link the node is on, the last error of the log - are tested on a computer in `tests/test_base.cpp`. The report is information only: the node decides nothing from it and nothing is sent back. The broker must let the node write `armor/health/<node>` (`scripts/mqtt_identity.sh add` of ARMOR-DEVOPS does it for a new node, `health-report` for one installed earlier); the server judges the reports and raises its warnings. It has not run on a board.

**A web request that does not end.** Each of the two servers (plain and HTTPS) answers one request at a time. A task of its own (`web-watch`) looks every five seconds: a request running for 20 seconds is logged once as an error, `web stuck 25 s: GET status (internal 120/31 KB)` (free internal memory and biggest block), and the health report takes that line to the server although the panel does not answer. A request that ended after 5 seconds or more is a warning. The firmware upload and the core dump download are left out; the line carries no query and no user name. It does not restart anything. Not tried on a board.

## Control from the server

The server can give the node one typed order without the configurator being opened: `restart`, `pause`, `resume`, `standby`, `identify`, `diagnostics`, `maintenance_on` and `maintenance_off`, on `armor/control/<node>/command` (and, to arm only, on `armor/control/all/command`), answered on `armor/control/<node>/result` (the `node_control_command` and `node_control_result` messages of ARMOR-COMMON, see its `docs/CONTRACTS.md`). Only the server's identity may write there (the broker's access list), a node that is not set up or has no broker listens to nothing, and the node acts only on an `execute` that carries the one-time token it gave for that very operation within the last thirty seconds. There is no factory reset, no erase of the settings or the Wi-Fi credentials, no deep sleep and no wake timer.

* `restart` is the clean restart (the connections are closed first), at most one a minute; it sends `restarting` before it goes and may wait a rolling slot so that nodes never restart in the same half minute.
* `pause` stops the node's work for 60 to 3600 seconds (an hour when none is said) and the work starts again by itself; a restart ends it. `standby` switches the work off with no end and keeps that across restarts (the node boots straight into it): the node stays on the network, answers every order and its health report says `standby` since when and for whom. `resume` ends either. Standby is not a power-off.
* `restart`, `pause` and `standby` are refused (`busy_update`, `busy_upload`, `busy_slot_copy`) while the node installs a firmware, receives an upload or copies a slot.
* `identify` shows the node for 5 to 300 seconds (30 when none is said), never with a siren. `diagnostics` answers a read-only snapshot. `maintenance_on` and `maintenance_off` set a flag the node keeps in memory and reports in its health report, for the server to hold back the node-offline alert.

While paused or in standby the node publishes no targets (the telemetry task returns before it builds a message) and no presence from its presence sensors; the heartbeat, the information message and the health report go on, so the server still sees the node. An output or PWM pin with a safe state goes to it (`keep` leaves it where it is), and orders for the pins are refused until the node resumes.

The rules are in `core/control_gate.hpp` and are tested on a computer (`tests/test_control.cpp`, against the shared vectors of ARMOR-COMMON); `main/node_control.cpp` does the talking, the one-second timer and the flash. Orders from Studio have been used with real nodes on the bench; not each order has been recorded one by one.

Before the node goes quiet on purpose it tells the server, so that the server holds back the node-offline alert for a bounded time instead of raising an alarm for a restart it knows about: the retained message `armor/control/<node>/maintenance` (the `node_maintenance` contract, QoS 1) says `active`, the `reason` (`restart`, `pause`, `standby`, `update`, `upload`, `operator`) and for how long the node expects to be quiet. It is published with the acknowledgement of a restart (before the reboot delay ends), when a pause or a standby begins, and before a firmware install, a slot copy or a panel upload starts; it is cleared (`active` false, also retained) when the node is back and connected (not when it boots into standby: a standby keeps saying `standby` until it is resumed), when a pause ends or is resumed, and when an update, a copy or an upload ends without a restart. A window that is never closed ends by itself when its time is over, so a node that failed to come back does not leave a stale `active`. The node's access list lets it publish only its own `maintenance` topic. The rules are in `core/control_gate.hpp` (`MaintenanceSignal`) and are tested on a computer. It has not run on a board.

## Diagnostics: how the last run ended, the safety of the settings and the diagnostic package

What the node says about itself when it misbehaves, so that nobody has to be at the board with a cable. The rules are one piece of code shared by the five kinds of node and tested on a computer (`core/boot_report.hpp`, `core/config_snapshot.hpp`, `core/diag_package.hpp`, `tests/test_diag.cpp`); `main/node_diag.cpp`, `main/node_guard.cpp` and `main/node_store.cpp` do the talking and the flash. **None of it has run on a board yet.**

* **How the last run ended (the `boot` member of the health report).** After a start that was not clean (a crash, a watchdog, a sag of the supply, an allocation that failed, a restart of the node's own guard) the health report carries, for the first ten minutes of the run, the cause (`panic`, `task_watchdog`, `interrupt_watchdog`, `other_watchdog`, `brownout`, `power_glitch`, `cpu_lockup`, `out_of_memory`, `guard_missing_task`, `guard_low_memory`, `guard_dead_man` or `guard`), the reset reason of the chip, how long the node had run and the internal memory it had at the last look the guard took (every two seconds, in memory that survives a software restart), whether a core dump is waiting in flash, and whether someone asked for the restart on purpose. A clean start (power on, the reset pin, a restart someone asked for) says nothing. The server keeps it once, in the node's log of restarts and in the History.
* **The memory gate and the core dump in the health report.** `memory_gate` says whether new panel connections are being refused now (closed or open, how many times it changed, and the levels it works by) and `coredump` whether a core dump is waiting (and its size).
* **The core dump.** A crash writes its core dump (ELF, with a checksum, up to 32 tasks) to the `coredump` partition. The panel's *Update* page has a *Crash report (core dump)* card for administrators: look for it (the task, the place and the reason), download it, or erase it. The routes (`GET /api/v1/coredump/info`, `GET /api/v1/coredump`, `POST /api/v1/coredump/erase`) need the administrator's session like every other panel request, and the dump is never written to the log or sent over the broker: it can hold the memory of the moment of the crash, secrets included. The partition is 128 KB in the partition table of this repository; a board flashed by cable before that has the older 64 KB one (a partition table is not changed by an update over the air), where a long dump may not fit and the node then shows none.
* **Sealing the stored secrets (optional, off by default).** The setting `security.seal_secrets` (System page of the panel) keeps the passwords, tokens, keys, PINs and password hashes the node stores sealed with ChaCha20-Poly1305 and leaves everything else readable. It rewrites the stored values when it is turned on or off, one at a time, and loses nothing if the node stops in the middle; a value says by itself whether it is sealed. The key is a record in the `nvs_keys` partition of the same flash chip: no eFuse is burned and the flash is not encrypted, so this does **not** protect against someone who holds the board and reads the chip; it keeps the secrets out of a copy of the settings or a reading of the store. A node installed with the earlier partition table has no such partition and keeps its secrets as they were.
* **Settings that survive an update.** Right before a firmware is installed (from GitHub or by an upload to the panel) the node keeps a copy of the stored settings next to them, with the version that wrote it and a check number. At every start the stored settings are read with the tolerant reader and the copy too; the copy is used only when the stored text cannot be read at all, or when it loses fewer fields. Fifteen seconds after the start the stored text is read again and compared with what the node expects: a difference (a failed save, a damaged store) is written again once, and the health report says `config_check` (`snapshot` `restored` or `failed`, `reverted` `reapplied` or `failed`) for the first ten minutes.
* **The diagnostic package and the log on request.** An administrator can ask the node, through the server, for its `diagnostics` with `detail` `package` or `log` (the order of "Control from the server", with the same two steps and the same one-time token). The answer carries the memory as it is now, the tasks with the least stack each one has had, why the node last started, the versions it runs, a **short list of settings** and the newest few kilobytes of the log; a node sends at most one every fifteen seconds. The settings are carried the other way round from "everything but the passwords": only the leaves of a fixed list of names (modes, intervals, channels, language, switches) go in, as short text, and the address of the broker only as scheme, host and port; a name that says pass, secret, token, key, pin, user, cert, session and the like is never carried even if its leaf is on the list; every value found under such a name is also washed out of the whole package, the log included, and the log is washed of what looks like a credential (`password=...`, `Authorization: Bearer ...`, a user and password in an address, a long run of hexadecimal digits). A test builds a package from settings full of passwords, keys and names of the house and looks for each one in the answer.

## Address of the node: DHCP or fixed

Every board offers it, with only Wi-Fi or with a cable, for whichever connection the node uses: on the *Network* page and on the first screen (set-up). Automatic (DHCP) is the default; a fixed address takes the address, mask and gateway (checked together) and up to two DNS servers (with none, the gateway is used). A change applies after a restart.

**A wrong fixed address.** The node counts it as having an address, so the set-up access point does not open for it: it opens by itself only when the node has no network of its own and gets no address in 90 seconds. To correct a wrong one, join the node's own Wi-Fi network (keep it switched on, *Wi-Fi* page) and open `192.168.4.1`. An access point bridged to the cable has no 192.168.4.1 of its own. As a last resort hold BOOT for 8 seconds in the first 30 seconds after power-up (erases users and settings).

## Backup networks and brokers that are switched off

Each saved backup Wi-Fi network (*Wi-Fi* page) and backup broker (*Broker* page) has a switch. Switched off, the entry stays saved with its password, also in the copy of the settings, and the node neither tries it nor checks it. The `enabled` member of `sta.backup[]` and `mqtt.backup[]` is on when a document or the stored settings do not say.

## What a session alone may not do

These protections are on by default. A node that was already set up keeps the choices stored in it, except the first one, which is new; the panel says when one is off.

| Setting | What it does |
|---|---|
| `security.sensitive_lock` | A firmware uploaded by hand (`POST /api/v1/ota`), a change or a copy of the firmware slot (`ota/switch`, `ota/copy`), the download of the settings (`config/export`) a change of the address or port of the MQTT broker or of a backup broker (not the first one of a new node) and any save that switches a protection off or replaces the key of the orders need HTTPS and the administrator's password again, sent percent-encoded in the header `X-Armor-Password`. Over plain HTTP they answer `https_required`; without the password, `password_required` |
| `security.ota_require_sig` | A firmware uploaded by hand must come with the signature of its release (the `.sig2` file) in the header `X-Armor-Signature`; the panel has a box for the file |
| `security.control_require_sig` | The orders of the server to the node itself are read only when signed with the node's command key, once the node has one |
| `security.seal_secrets` | The stored secrets are sealed in the flash |

The downloaded settings leave out the key of the orders unless asked for (`config/export?order_key=1`, a box in the panel). The set-up code and the PIN of a Bluetooth pairing are printed on the USB console only, never in the log the panel shows. None of this has run on a board yet.
