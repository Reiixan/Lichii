# Lichii bug report server

Receives the ZIPs that Lichii sends when a player presses Ctrl+F12, keeps them private, reads what is in them, and
groups reports that look like the same problem.

It has two ports that never share routes:

| Port | For | Login |
|---|---|---|
| 8770 | Uploads from the app: [UPLOAD-API.md](UPLOAD-API.md) | None. A report can only be sent, checked or deleted with its own key |
| 8780 | The private dashboard: [API.md](API.md) | Cloudflare Access. Without it, every request is refused |

The dashboard pages are plain HTML, CSS and JavaScript in `web/`, built into the program. They load nothing from other sites.

## What it stores

- Everything is in one data directory: `reports.sqlite3`, and the ZIPs in `zips/`, including unfinished uploads.
- **Sender addresses are never stored or logged.** Rate limits keep a hash in memory with a random seed that is lost at
  every restart.
- ZIPs can hold game textures, shaders and memory. Keep the data directory and its backups private.
- ZIPs are read one at a time in a separate process with hard memory, CPU and time limits. Nothing is unpacked to disk.
- A report is deleted after 90 days, also when it is pinned. When the store is full, the oldest unpinned ZIPs go first.
  The server stops taking reports before the disk runs low.

## Settings

Put these in `.env.server`, one `NAME=value` per line, without quotes.

| Name | Default | Meaning |
|---|---|---|
| `BUGREPORTS_ACCESS_TEAM_DOMAIN` | | `name.cloudflareaccess.com`. Set it together with the next one |
| `BUGREPORTS_ACCESS_AUD` | | The Access application's audience tag, 64 hexadecimal digits |
| `BUGREPORTS_MAX_ZIP_MIB` | 256 | Largest ZIP, up to 1024 |
| `BUGREPORTS_STORE_GIB` | 20 | Space for all ZIPs |
| `BUGREPORTS_DAILY_GIB` | 10 | New uploads in a day |
| `BUGREPORTS_MIN_FREE_GIB` | 15 | Refuse uploads when the disk has less free space than this |
| `BUGREPORTS_RETENTION_DAYS` | 90 | How long a report is kept |
| `BUGREPORTS_PAUSED` | 0 | `1` refuses new reports and keeps the dashboard running |
| `BUGREPORTS_CAPY_WEBHOOK_URL` | | Turns on "Send to Capy". See [Send problems to Capy](#send-problems-to-capy) |
| `BUGREPORTS_CAPY_PER_DAY` | 5 | Problems sent to Capy in a day, up to 100. The day starts at midnight UTC |
| `BUGREPORTS_MESSAGE` | | A short text the app can show, for example why sending is paused |

After a change, run `sudo docker compose up -d`. A wrong value stops the server from starting, and
`sudo docker compose logs` says which one.

## Set up

This assumes a Linux machine with Docker, Docker Compose 2.30 or later, and a `cloudflared` tunnel that runs on the
machine itself and sends a hostname straight to a local port. `sudo` is only needed for Docker and the data directory.

### 1. Start the server

From `tools/bug-reports-server/`:

```sh
sudo install -d -m 0700 -o 65532 -g 65532 data
cp .env.server.example .env.server
sudo docker compose up -d --build
curl --fail http://127.0.0.1:8770/healthz
curl http://127.0.0.1:8780/
```

The last command must answer `login_not_configured`. Both ports are open on this machine only. Don't publish them on
the network: the upload port trusts the sender address that Cloudflare adds.

To keep the data somewhere else, set `BUGREPORTS_HOST_DATA_DIR` for every `docker compose` command, for example in a
file named `.env`. The directory needs the same owner.

### 2. Put a login on the dashboard

Do this before the dashboard gets a hostname. In Cloudflare Zero Trust:

1. Add a self-hosted Access application for `bugs.zortos.me`, with a policy that allows only the people who should
   see reports.
2. Copy the team domain and the application's audience (AUD) tag into `.env.server`.
3. Run `sudo docker compose up -d`. `curl http://127.0.0.1:8780/` must now answer `login_required`.

The server checks the signature, audience, issuer and expiry of Cloudflare's token on every request, so a mistake in the
tunnel can't open the dashboard.

### 3. Add the hostnames to the tunnel

| Hostname | Service | Access application |
|---|---|---|
| `bugs.zortos.me` | `http://127.0.0.1:8780` | Yes |
| `lichii-bugs.zortos.me` | `http://127.0.0.1:8770` | No. The app can't sign in |

Also add a rate limiting rule for `lichii-bugs.zortos.me/v1/`: 200 requests in 10 seconds per address. Make sure no
browser challenge or bot rule applies to that hostname, because the app can't answer one.

Cloudflare's Free plan has one rate limiting rule for the whole domain. If it is already taken, leave it alone and skip
this step. The server's own limits still apply, but they count reports, not requests, so they don't stop a flood of
requests. If one happens, remove the `lichii-bugs.zortos.me` route from the tunnel. The dashboard keeps working.

**Rocket Loader:** if it is on for the domain, turn it off for `bugs.zortos.me` with a Configuration Rule. It rewrites script
tags, and the dashboard's policy blocks the result, so the page stays empty. The pages also ask Cloudflare to leave them alone,
with `data-cfasync="false"` and `Cache-Control: no-transform`. Turn off email obfuscation in the same rule.

### 4. Check it

```sh
curl --fail https://lichii-bugs.zortos.me/v1/status
python3 -I send_sample.py https://lichii-bugs.zortos.me --count 1 --megabytes 20
```

Then open `https://bugs.zortos.me`, sign in and check that the sample is there. `send_sample.py --delete` removes each
report again after it is confirmed.

## Send problems to Capy

Without a webhook, the dashboard's "Send to Capy" button prepares a brief to copy. With one, it starts a Capy thread after you
confirm. Every thread costs money.

1. In Capy, create an automation with an **Incoming webhook** trigger. Turn **AI triage** off, because it can skip a brief that
   the dashboard already reported as accepted. Set the automation's own daily limit no lower than `BUGREPORTS_CAPY_PER_DAY`, for
   the same reason. Capy treats the brief as data, so the automation's prompt has to say what to do with it.
2. Put the webhook's address in `.env.server` as `BUGREPORTS_CAPY_WEBHOOK_URL`, and run `chmod 600 .env.server`. The address is a
   password: anyone who has it can start threads. The server never logs it or shows it on the dashboard.
3. Run `sudo docker compose up -d`.

If the address leaks, rotate it in Capy. The old one stops at once. Remove the setting to go back to copying.

The brief has what players typed, up to 300 characters from each of the 20 newest reports. [API.md](API.md) lists the rest.

## Back up and restore

A backup is safe while the server runs. It goes to standard output:

```sh
sudo docker compose exec -T bug-reports /bugreports backup > bug-reports.tar
```

`backup --no-zips` keeps the reports, notes and problems and leaves the ZIPs out, which makes a small file. Backups
hold private data: store them encrypted or on a device only you can reach. If the command fails, the file is not usable.
Unfinished uploads are not included.

Restore only works into an empty data directory, and refuses an archive that is cut off or damaged:

```sh
sudo docker compose down
sudo mv data data.old
sudo install -d -m 0700 -o 65532 -g 65532 data
sudo docker compose run --rm -T --no-deps bug-reports restore < bug-reports.tar
sudo docker compose up -d
```

## Update

```sh
git pull
sudo docker compose up -d --build
```

Uploads that were running continue after the restart.

## Work on it

With Go 1.26 or later, on Linux:

```sh
go test ./...
BUGREPORTS_LOCAL_LOGIN=1 BUGREPORTS_MIN_FREE_GIB=1 go run .
python3 -I send_sample.py http://127.0.0.1:8770 --count 25
```

The dashboard is then at `http://127.0.0.1:8780`. `BUGREPORTS_LOCAL_LOGIN` lets in anyone on this computer. It only
works on a loopback address and refuses requests that came through Cloudflare. `BUGREPORTS_DATA_DIR` moves the data
directory from `./data`.

The browser tests in `webtest/` start the server, fill it with invented reports and use the pages in Chrome. They need
Node 22 or later and Python 3:

```sh
cd webtest && npm ci && npm test
```

`CHROME=/path/to/chromium` picks another browser. `webtest/seed.py` fills an empty development server with the same reports.
