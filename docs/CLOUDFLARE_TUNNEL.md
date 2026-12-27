# Phone remote through a Cloudflare Tunnel

A [Cloudflare Tunnel](https://developers.cloudflare.com/cloudflare-one/networks/connectors/cloudflare-tunnel/) lets phones run the show over mobile data. A small program, `cloudflared`, connects out from the audio server's computer to Cloudflare, so no router port is opened. There are two ways to run it:

| | [A. LivePlay runs it](#a-liveplay-runs-the-tunnel) | [B. You run `cloudflared`](#b-you-run-cloudflared-yourself) |
|---|---|---|
| For | A show computer with the desktop app | A server without the app, such as a rack server |
| `cloudflared` | Downloaded, checked and updated by LivePlay | Installed and updated by you |
| Runs | While the desktop app is open | As a system service, also after a reboot |
| Host name goes in | **Away from the venue** | **Extra host names** |
| QR code for the internet address | Yes | No, open or bookmark the address |

Use one of them, not both for the same server.

## What both need

- A LivePlay version that has **Settings → Phone Remote**.
- At least one account under **Settings → Accounts**. The tunnel only works with accounts: every phone signs in.
- `cloudflared` on the **same computer** as the audio server. The server counts failed sign-ins per visitor only then; from another computer, all visitors share one count.

Traffic passes through Cloudflare, which ends the HTTPS connection and could technically read it. Only control and state go through the tunnel. The audio plays on the server.

### Quick tunnel or your own domain

| | Quick tunnel | Your own tunnel |
|---|---|---|
| Needs | Nothing | A Cloudflare account with your own domain, and the tunnel's token |
| Address | Random, `https://….trycloudflare.com`, new after every start | Your host name, always the same |
| Phones | Scan the new code and sign in again after every start | Stay signed in for 30 days |
| Good for | Trying it out, a one-off | Shows |

Cloudflare offers quick tunnels for testing, without a guarantee that they stay up. If `cloudflared` restarts in the middle of a show, the address changes and every phone has to be set up again. For a show, use your own tunnel.

### Create your own tunnel at Cloudflare

Skip this for a quick tunnel.

1. In the Cloudflare dashboard, open **Networking → Tunnels** (older menus: **Zero Trust → Networks → Tunnels**) and create a tunnel.
2. Cloudflare shows an installation command. The long string at its end is the **token**. Copy it and treat it like a password: whoever has it can run your tunnel. Run the command only for way B.
3. In the tunnel's **Routes**, add a **Published application**: your host name, for example `remote.example.org`, with the service URL `http://localhost:4480`. Use `http`, not `https`, and your own port if you changed it.

## A. LivePlay runs the tunnel

The desktop app and the audio server run on the same computer.

1. Under **Settings → Server**, choose the option that runs the audio engine on this computer. If a server is already running on that port, LivePlay uses it. When the app is set to connect to a server on another machine, the tunnel does not start, even with the address `127.0.0.1`.
2. Under **Settings → Phone Remote**, switch on **Allow phones and tablets to control this show**.
3. Under **Away from the venue**, choose the kind of tunnel:
   - **Quick tunnel**: nothing to enter.
   - **My own tunnel and domain**: enter the host name and the token, and click **Save**. The token is stored encrypted with the computer's keychain.
4. Click **Start tunnel**. On first use LivePlay downloads the latest `cloudflared` from Cloudflare's GitHub releases and runs it only if its checksum matches the one published there.
5. Scan the QR code with the phone and sign in.

The tunnel stops when LivePlay quits, even if the audio server keeps running, and starts again with LivePlay, a quick tunnel with a new address. While it runs, the computer does not go to sleep.

`cloudflared` is updated separately from LivePlay. When you start the tunnel or LivePlay starts it, it looks for a newer version, at most once a day. If that fails, the copy already on the computer is used. A tunnel that restarts by itself is never updated, so nothing changes in the middle of a show. Start the tunnel once before the show, while there is time to react.

The audio server has to know the address. LivePlay tells it, but with accounts on it can only do so while an administrator is signed in to the desktop app.

## B. You run `cloudflared` yourself

The audio server runs without the desktop app. The example is for Debian or Ubuntu with systemd.

### 1. Run the audio server as a service

The desktop packages contain the server and the web interface. Install the `.deb` and create a user for the service:

```sh
sudo apt install ./<package>.deb
sudo useradd --system --create-home --groups audio liveplay
```

Create `/etc/systemd/system/liveplay.service`:

```ini
[Unit]
Description=LivePlay audio server
After=network-online.target sound.target
Wants=network-online.target

[Service]
User=liveplay
ExecStart=/opt/LivePlay/resources/server-bin/liveplay-server --port 4480 --data-dir /var/lib/liveplay --web-root /opt/LivePlay/resources/app.asar.unpacked/.output/public
StateDirectory=liveplay
Restart=always
TimeoutStopSec=10

[Install]
WantedBy=multi-user.target
```

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now liveplay
systemctl status liveplay
```

- `--web-root` is required. Without it phones get no interface.
- `--data-dir` keeps accounts and settings outside the installation, so they survive updates.
- For a server you built yourself, use `server/build/liveplay-server` and `client/.output/public` (from `npm run build:client`), both as absolute paths.

### 2. Set it up from another computer

On the same network, with the desktop app:

1. Under **Settings → Server**, choose the option that connects to a server on another machine and enter `http://<server-ip>:4480`.
2. Under **Settings → Accounts**, create an administrator account and sign in. Do this right away: until there is an account, anyone on the network can control the server.
3. Under **Settings → Phone Remote**, switch on **Allow phones and tablets to control this show**.
4. Under **Extra host names**, enter the tunnel's host name, for example `remote.example.org`, and click **Save**. Without this the server refuses requests for that name.

**Away from the venue** is not shown here, because the app only runs a tunnel next to its own server.

### 3. Run the tunnel as a service

On the server, [install `cloudflared`](https://developers.cloudflare.com/cloudflare-one/networks/connectors/cloudflare-tunnel/downloads/) and register it with the token:

```sh
sudo cloudflared service install <token>
systemctl status cloudflared
```

To try it without a service first, run `cloudflared tunnel run --token <token>`.

Then switch off the phone's Wi-Fi, open `https://remote.example.org` and sign in.

#### Quick tunnel without the app

To try it without a Cloudflare account, skip the service and run:

```sh
cloudflared tunnel --url http://localhost:4480 --http-host-header localhost
```

It prints the random address. `--http-host-header localhost` is needed because the server does not know that address; nothing has to go into **Extra host names**. Phones still have to sign in. If `~/.cloudflared/config.yml` exists, `cloudflared` may refuse a quick tunnel; move that file away first.

Allow port 4480 only on the local network in the server's firewall. The tunnel needs no incoming port.

## Troubleshooting

| Symptom | Check |
|---|---|
| **Away from the venue** is missing | Phone remote is on, and the app runs the audio engine on this computer (way A) |
| "The tunnel only runs next to this computer's own audio server" | **Settings → Server** is set to a server on another machine |
| Error 502 on the phone | The audio server is running, and the route's service URL is `http://localhost:4480`, not `https` |
| "this server does not answer to that host name" | Way A: sign in to the desktop app as an administrator. Way B: add the host name under **Extra host names** |
| "remote access is off" | Switch on phone remote |
| The page says to set up an account first | Accounts are off. Create one under **Settings → Accounts** |
| The phone gets no LivePlay page, only an error | Way B: the server runs with `--web-root`, and that folder contains `index.html` |
| A phone that worked before cannot reach the page | A quick tunnel has a new address after every start. Scan the current code |
| "Cloudflare is limiting quick tunnels right now" | LivePlay keeps trying. Wait, or use your own tunnel |
| Tunnel does not connect | The network allows outgoing connections to Cloudflare on port 7844 |
