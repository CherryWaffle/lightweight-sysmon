# sysmon

A tiny web page with this computer's CPU, RAM, swap, temperatures, battery, disk, Docker containers and the
processes using the most RAM. Made to be opened on a phone. Plain Node, no packages; it reads Linux's own
files under `/proc` and `/sys`, so it uses about 40 MB and does nothing while nobody is looking.

## Run it

```sh
node server.js          # http://<this computer's IP>:5199
```

Start it now and on every login (a systemd user service, no sudo):

```sh
sh install.sh
```

It prints the addresses to open. From anywhere, use the Tailscale one (100.x.x.x); at home, the Wi-Fi one.
On the phone, "Add to Home Screen" makes it open like an app.

Stop or remove: `systemctl --user disable --now sysmon && rm ~/.config/systemd/user/sysmon.service`.

## Settings

- `SYSMON_PORT` (default 5199), `SYSMON_HOST` (default `0.0.0.0`: every network; `127.0.0.1` for this computer only).
- If the firewall is on and the phone cannot connect: `sudo ufw allow 5199/tcp`.

## What it shows to the network

Anyone who can reach the port sees the numbers, the container names and the top programs' names (never their
command lines). Keep it to your home Wi-Fi and Tailscale; do not forward the port on a router.
