# sysmon

A tiny web page showing how a Linux computer is doing: CPU, RAM, swap, temperatures, fans, battery, disk, network,
Docker containers and the programs using the most RAM. Made to be opened on a phone. Not related to Microsoft's Sysmon.

<p>
  <img src="screenshots/top.png" width="320" alt="The page on a phone: CPU with a graph, RAM, swap, temperatures, fans, battery and disk">
  <img src="screenshots/bottom.png" width="320" alt="Further down: power in watts, download and upload speed, Docker containers and the programs using the most RAM">
</p>

(The names and numbers in these pictures are made up.)

- **No packages.** Plain Node and one HTML page, under 650 lines together. Nothing to `npm install`, nothing to build.
- **Light.** systemd counts about 12-20 MB of RAM for it (tools that include Node's shared files show about 60 MB).
- **Idle when nobody is looking.** It stops sampling 30 seconds after the last page closes or the phone locks.
- **Read-only.** It reads Linux's own files under `/proc` and `/sys`; nothing on the page can change the computer.

## What you see

| Card | Shows | Turns amber / red at |
|------|-------|----------------------|
| CPU | total %, load averages, a 2-minute graph, a bar per thread | 70% / 90% |
| RAM | used % and size; memory Linux can free on demand counts as free | 75% / 90% |
| Swap | used % and size | 50% / 85% |
| Temperatures | CPU, hottest core, SSD, Wi-Fi, board and GPU when found; every sensor under "All sensors" | 75 °C / 90 °C |
| Fans | each fan's speed in RPM; hidden if none is found. Always 0 on an HP laptop? See [Fan speed on HP laptops](#fan-speed-on-hp-laptops) | - |
| Battery | charge %, and whether it is charging, discharging or plugged in; hidden if there is no battery | 30% / 15% left |
| Disk | used % and free space of the root file system (`/`) | 80% / 92% |
| Power | watts being used now, a 2-minute graph, and the watts charging the battery; see [Watts](#watts) | - |
| Download, Upload | the speed now, a 2-minute graph, and the total since startup; hidden if there is no network card. 1 MB/s is 8 Mbps | - |
| Docker | each running container's RAM, memory limit and CPU (100% = one full core); hidden if there is no Docker | 80% / 95% of its limit |
| Using the most RAM | the top 8 processes over 50 MB, or over 1% of RAM on computers with less than 5 GB | 10% / 20% of all RAM |

A container without a memory limit turns amber at 15% and red at 25% of the computer's RAM.

## Needs

- Linux. The installer also needs systemd.
- Node 18.15 or newer.
- For the Docker card: cgroup v2 with Docker's systemd driver (the default on current distributions), and a user
  that can use Docker without `sudo`. Without Docker, the other cards still work.

## Run it

```sh
git clone https://github.com/CherryWaffle/lightweight-sysmon.git
cd lightweight-sysmon
node server.js          # http://<this computer's IP>:5199
```

Start it now and on every login (a systemd user service, no `sudo`):

```sh
sh install.sh
```

It prints the addresses to open: at home, use the Wi-Fi one; from anywhere, use the Tailscale one (100.x.x.x) if you
have Tailscale. On the phone, "Add to Home Screen" makes it open like an app.

The service is limited to 96 MB of RAM, runs at low priority and restarts if it crashes. The installer also asks
systemd to keep it running while you are logged out.

## Look after it

```sh
systemctl --user status sysmon       # is it running?
journalctl --user -u sysmon          # its log
systemctl --user restart sysmon      # after changing server.js or page.html
node test.js                         # check it
```

If you move or rename the folder, run `sh install.sh` again from the new place, then restart it.

Remove it: `systemctl --user disable --now sysmon && rm ~/.config/systemd/user/sysmon.service`

## Settings

Environment variables, read when it starts:

| Variable | Default | Meaning |
|----------|---------|---------|
| `SYSMON_PORT` | `5199` | the port |
| `SYSMON_HOST` | `0.0.0.0` | the address to listen on; `127.0.0.1` means this computer only |
| `DOCKER_SOCK` | `/var/run/docker.sock` | Docker's socket |

The installer keeps `SYSMON_PORT` (`SYSMON_PORT=8080 sh install.sh`). For the others, run
`systemctl --user edit sysmon`, add the lines below, then restart it:

```ini
[Service]
Environment=SYSMON_HOST=127.0.0.1
```

## Watts

The Power card says what it is measuring:

- **On battery: the whole computer**, as reported by the battery. Some batteries report wrong watts, so sysmon compares
  them with how fast the charge really drops. If they disagree, it shows the real drop instead, averaged over the last
  30-90 seconds. That takes about 30 seconds after you open the page; until then you see the processor only, if its
  meter can be read (see below).
- **Plugged in: the processor only.** Laptops do not report what the charger supplies. The screen, disk, Wi-Fi and any
  separate graphics card are not included, so the real figure is higher. While the battery charges, the watts going
  into it are shown on their own line.

The processor's meter (RAPL, on Intel and many AMD processors) can be read only by root. To let your own user read it,
run this once:

```sh
echo 'ACTION=="add", SUBSYSTEM=="powercap", KERNEL=="intel-rapl:?", RUN+="/bin/chgrp '"$(id -gn)"' /sys%p/energy_uj", RUN+="/bin/chmod g+r /sys%p/energy_uj"' | sudo tee /etc/udev/rules.d/90-sysmon-power.rules
sudo udevadm control --reload
sudo udevadm trigger --action=add --subsystem-match=powercap
```

Linux keeps it to root because very precise power readings can help a malicious program on the same computer guess
secrets such as encryption keys (the "PLATYPUS" attack). Any program running as you, or as anyone in your main group
(`id -gn`), could then read it, so skip this on a computer you share or run untrusted programs on. To undo it, delete
that file and restart the computer.

Without a battery or a processor meter, the card is hidden.

## Fan speed on HP laptops

On many HP laptops Linux always says 0 RPM, even with the fans running. The chip that runs the fans (the "embedded
controller") does know the speed, but only root may read it. With sysmon already installed, run this once:

```sh
sudo sh hp-fans.sh
```

It changes sysmon from your own service to a system service that still runs as you, not as root. systemd opens the chip
read-only and hands it to sysmon; nothing extra keeps running. Needs systemd 253 or newer. Afterwards `sh install.sh`
restarts sysmon without `sudo`; for its state and log, leave out `--user` from the commands above. It keeps your
settings; to change them later, use `sudo systemctl edit sysmon`.

If you move the folder, run `sh install.sh` and then this again.

**Little tested.** On the one HP laptop tried so far the numbers follow the fans. Several others keep them in the same
place, but on some models they may mean something else, and the conversion to RPM has not been measured. If the speeds
do not follow the noise, undo it:
`sudo systemctl disable --now sysmon && sudo rm /etc/systemd/system/sysmon.service && sh install.sh`

## Security

There is no password and no HTTPS. sysmon answers only this computer, private network addresses (such as home Wi-Fi) and
Tailscale; every other address is refused. **Public Wi-Fi often uses private addresses too**, and some mobile and
internet providers use them between their customers, so people on the same network may still see the page. So may
containers on this computer. To answer only over Tailscale, set `SYSMON_HOST` to this computer's Tailscale address.

A website you visit cannot read the page through your browser: sysmon answers only when it is opened by an IP address, a
name without a dot (`my-pc`), or one ending in `.local`, `.lan`, `.home.arpa`, `.internal` or `.ts.net`.

Anyone who gets an answer sees the numbers, the computer's name, the container
names and the top programs' names. For Node and Python programs that includes the script's file name, but never the
rest of the command line, nor code given with `-c` or `-e`: those can hold passwords.

Do not put it behind a reverse proxy without a password: the proxy counts as this computer. With
one, let the proxy send `Host: localhost`. Do not forward the port on a router.

## How it works

- `server.js` serves the page at `/` and the numbers as JSON at `/api/stats`. While someone is looking, it samples
  every 2 seconds.
- `page.html` is the whole page: styles, script and graph. It asks for new numbers every 2 seconds, only while it is
  on screen.
- Docker's socket is asked only for the list of containers, at most every 10 seconds. Their RAM and CPU come from
  cgroup files, which is much cheaper than `docker stats`.
- `install.sh` writes and starts the systemd user service.

The JSON works for scripts too. Sizes are in bytes:

```sh
curl -s http://localhost:5199/api/stats
```

## If something is wrong

- **The phone cannot connect:** check that both are on the same network. If the firewall is on:
  `sudo ufw allow 5199/tcp`.
- **"Cannot reach Docker", or no Docker card:** Docker is not running, or your user cannot use it. Check with
  `docker ps`.
- **A container shows "–" for RAM:** its cgroup was not found; see the Docker line under "Needs".
- **"No sensors found":** Linux has no driver loaded for them. `sensors-detect` from `lm-sensors` can help.
