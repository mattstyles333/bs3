<h1><img src="logo/logo.svg" alt="BS3" height="120"></h1>

**BS3** is a fast, lightweight S3-compatible object store in one binary, written in [Blood](https://github.com/anomalyco/blood), with a built-in FUSE mount. It aims to be a drop-in replacement for Garage and MinIO.

BS3 is a fork of [**s0** by subplanehq](https://github.com/subplanehq/s0), under the Apache License 2.0. The object store is their work; BS3 adds to it. Names from s0 (`S0_*`, `/s0/*`, the `s0` command, disk formats) keep working.

> **Pre-alpha. Don't keep your only copy of anything here.** Blood's cryptography and TLS are **unaudited**: put Caddy (included) or your own proxy in front, and treat encryption at rest as a preview. Cluster tests have run as several processes on one computer, not on separate machines.

## One machine

Needs Linux (x86-64-v3) and Blood 0.0.25.

```sh
blood pkg fetch && blood build server.main -o bs3
mkdir -p /tmp/bs3
MINIO_ROOT_USER=admin MINIO_ROOT_PASSWORD=change-this ./bs3 server --data /tmp/bs3 --listen 127.0.0.1:9000
```

Or a container with TLS: `deploy/build.sh && cd deploy && docker compose up -d`, then `https://localhost:9443`. On k3s: `kubectl apply -f deploy/kubernetes/bs3-single.yaml` after making the secrets in [deploy/README.md](deploy/README.md).

## Three machines (LAN or k3s)

One Raft log decides everything; any one of three machines may be lost.

- **Without Kubernetes:** follow "Three machines" in [deploy/README.md](deploy/README.md) (`install.sh --internal`, `s0 token create`).
- **k3s:** `kubectl apply -f deploy/kubernetes/bs3-cluster.yaml`, one pod per node.
- **One computer, to try:** `docker compose -f compose.cluster.yaml up -d` in `deploy/`.

## Several sites (WAN)

- **One stretched cluster:** `server --wan` slows Raft timings to suit WAN links, and `--zone` tells which machines fail together, so data and reads stay near. Writes need a majority of sites. See [bs3-multisite.yaml](deploy/kubernetes/bs3-multisite.yaml) (`BS3_WAN=1`, `BS3_ZONE`).
- **Independent clusters, active-active:** set up S3 bucket replication in both directions. Each site keeps writing while cut off. Conflicting writes and deletes are ordered by hybrid logical clock and site ID, so all sites pick the same winner, without loops. It is asynchronous: watch `bs3_replication_lag_ms` and `bs3_replication_pending`, as a lost site loses what it hadn't sent.

## Static websites (including Cloudflare)

Put a website configuration on a bucket, with S3 `?website` (index and error documents, redirects, routing rules) or the CLI (`bs3 website set site --index index.html --error 404.html`):

```sh
aws --endpoint-url https://s3.example.com s3 website s3://site --index-document index.html --error-document 404.html
```

Set `BS3_WEB_DOMAIN=web.example.com` (the server's `--web-domain`) and point `*.web.example.com` at BS3: bucket `site` is at `https://site.web.example.com`. For a custom domain, map it to a bucket, or a prefix of one (`bs3 domain set cdn.example.com site --prefix public/`). With [Caddyfile.website](deploy/Caddyfile.website), also list it in `BS3_CUSTOM_DOMAINS`; Caddy then gets its certificate on first use. A website is public to whoever can reach it, also if a bucket policy or public access block denies reads.

What a website answers:

- **Headers:** the object's `Cache-Control`, `Content-Type` and `Content-Encoding` as stored. A type of `application/octet-stream` or `binary/octet-stream` is guessed from the file name.
- **Caching:** `ETag`, with `304` for a matching `If-None-Match` (weak `W/` tags count), and `Range` requests with `206`.
- **CORS:** from the bucket's CORS rules, including the `OPTIONS` preflight and `Vary: Origin`.
- **Redirects:** `x-amz-website-redirect-location` on an object, and routing rules.

To serve files on the S3 paths (`/bucket/key`) instead, give the bucket a policy that allows `s3:GetObject` to `Principal: "*"`. That has no index or error documents.

**Behind Cloudflare**, either of these (examples in [deploy/README.md](deploy/README.md#serving-static-files-via-cloudflare)):

- **Cloudflare Tunnel (`cloudflared`)**, with no open inbound port: run `bs3 server --proxy 127.0.0.1 --web-domain web.example.com` and point `cloudflared` at `http://127.0.0.1:9000`. BS3 stays on loopback and believes `X-Forwarded-Proto` or `CF-Visitor` from there, so its redirects say `https://`.
- **Proxied DNS with Full (strict) TLS, to Caddy:** set `BS3_CADDYFILE=/etc/s0/Caddyfile.cloudflare` and a Cloudflare Origin CA certificate (`S0_TLS` for the S3 name, `BS3_WEB_TLS` for websites, each `"/certs/origin.pem /certs/origin.key"`).

## Mount a bucket

```sh
export BS3_ACCESS_KEY=... BS3_SECRET_KEY=...
bs3 mount --server https://s3.example.com mybucket/some/prefix /mnt/bs3
```

Linux only; needs `/dev/fuse` and `fusermount3`, not libfuse. `--mode s3` works with any S3 server (also MinIO and Garage). `--mode native` uses BS3's `/bs3/fs/v1/*` for batched stat, faster listing with change invalidation, and atomic rename. The default, `auto`, picks. Files are ordinary objects at their exact keys.

## Operating

- Health: `/bs3/health/live`, `/ready`, `/cluster` (also `/s0/…` and `/minio/health/…`).
- Metrics: `/bs3/metrics` with the bearer token from `BS3_METRICS_TOKEN` (containers) or `S0_METRICS_TOKEN`.
- `bs3 help` lists commands. `./check.sh` runs the unit tests, [tests/run.py](tests/run.py) the S3, security and client tests.

## Benchmarks

Measured on 2026-12-27 on one shared Linux x86_64 host (ext4, loopback HTTP, no TLS or encryption, one copy of the data). Servers and clients were pinned to the same CPU cores for every system: 2 for the server and 4 for the client (S3); 2 server, 2 FUSE and 2 client (mount). The page cache was dropped with `posix_fadvise` between phases of the large-object and mount tests, not of the 4 KB one. Results moved a lot between rounds and sessions, so read small gaps as noise. Several machines, TLS, real network and long runs were not measured.

- **BS3 main:** `45d8e71`, Blood 0.0.25, `--release --opt 3 --lto thin`. **v0.3.0:** `4591b7e`, Blood 0.0.24, `--lto thin`, so the compiler differs too.
- **Others:** MinIO `RELEASE.2026-12-21T00-09-29Z`, Garage 2.6.0 (LMDB, `replication_factor = 1`), s3fs-fuse 1.93.

**They do not sync alike** (`strace`): BS3 syncs its log and data before it confirms a write (3 `fdatasync` per 4 KiB PUT, more for some larger objects). MinIO on one drive does 1 per PUT. Garage by default (`metadata_fsync = false`, `data_fsync = false`) does **none**; with both on it does about 22.

### S3 server: BS3 main against v0.3.0

Means of 2 interleaved rounds, no errors.

| | main | v0.3.0 |
|---|---:|---:|
| Read 12,000 images of 115 KB, op/s | **2,873** | 1,380 |
| Read 20,000 ranges, op/s | **5,476** | 2,869 |
| Read 20,000 4 KB records, op/s | **12,572** | 7,316 |
| Read 128 MiB shards, MB/s | **720** | 417 |
| List 20,000 keys, s | **0.41** | 0.53 |
| Small read p99 at 505/s, ms | **12.7** | 42.4 |
| Write 12,000 images, op/s | 321 | 304 |
| Write 128 MiB shards, MB/s | 175 | 184 |
| Write 4 KB records, op/s | 686 | **823** |
| Small read p99 during a checkpoint, ms | 295 | **147** |
| Peak server memory, MB (2 rounds) | 154, 169 | 136, 154 |

<details>
<summary>The other phases, and 4 KB objects</summary>

Same run as above:

| | main | v0.3.0 |
|---|---:|---:|
| Save a checkpoint, MB/s | 194 | 270 |
| Restore a checkpoint, MB/s | 261 | 425 |
| Write a 2 GiB model, MB/s | 162 | 221 |
| Load a 2 GiB model, 8 readers, MB/s | 550 | 794 |
| Load a 2 GiB model, 32 readers, MB/s | 564 | 546 |

4 KB objects, a separate run one change before `45d8e71` (that change affects only larger objects). The two rounds disagree, so both are shown:

| op/s (connections) | main, round 1 | v0.3.0, round 1 | main, round 2 | v0.3.0, round 2 |
|---|---:|---:|---:|---:|
| GET (16) | 21,072 | 18,729 | 9,389 | 12,450 |
| GET (64) | 24,165 | 17,512 | 8,881 | 21,790 |
| GET (256) | 20,370 | 12,952 | 12,231 | 14,000 |
| PUT (1) | 58 | 67 | 63 | 57 |
| PUT (16) | 311 | 505 | 333 | 428 |
| PUT (64) | 914 | 1,191 | 1,390 | 1,047 |
| PUT (256) | 1,994 | 2,274 | 2,498 | 2,632 |

</details>

### S3 server: BS3 v0.3.0 against MinIO and Garage

An earlier run of the same day, with **v0.3.0, not main**: main was not measured alongside the others in one run. Medians of 3 rounds. Mind the sync counts above: Garage here syncs nothing. Don't compare numbers across the two S3 tables: they are different sessions.

| | BS3 v0.3.0 | MinIO | Garage (no sync) |
|---|---:|---:|---:|
| 4 KB GET/s, 64 connections | **27,646** | 3,097 | 1,503 |
| 4 KB GET p99, ms | **4.4** | 47.4 | 49.0 |
| 4 KB PUT/s, 1 connection | 117 | 80 | **342** |
| 4 KB PUT/s, 64 connections | **1,832** | 685 | 602 |
| 4 KB PUT/s, 256 connections | **4,915** | 650 | 498 |
| Write 115 KB images, op/s | 343 | **464** | 318 |
| Read 115 KB images, op/s | **3,287** | 1,200 | 559 |
| Read ranges, op/s | **6,194** | 805 | 236 |
| Read 4 KB records, op/s | **9,022** | 2,150 | 953 |
| Read 128 MiB shards, MB/s | 618 | 559 | 258 |
| List 20,000 keys, s | **0.47** | 5.33 | 0.89 |
| Load a 2 GiB model, 32 readers, MB/s | 632 | 484 | 271 |
| Small read p99 during a checkpoint, ms | **95** | 6,522 | 39,651 |
| Peak server memory, AI load, MB | **139** | 801 | 311 |

### FUSE mount

`bs3 mount` with `--cache-mb 64` (the default is now 32) against s3fs-fuse. Means of 2 interleaved rounds, no errors. The builds are from just before `45d8e71`. "native" and "S3" are `bs3 mount --mode`, on a BS3 server of the same version.

| | main, native | main, S3 | v0.3.0, native | s3fs on BS3 | s3fs on MinIO | s3fs on Garage |
|---|---:|---:|---:|---:|---:|---:|
| Read 64 MiB in order, MB/s | 83.0 | 67.2 | 26.6 | 97.8 | 49.2 | 39.8 |
| Write 64 MiB in order, MB/s | 59.6 | 78.7 | 19.8 | 37.6 | 34.0 | 28.4 |
| Random 16 KiB reads, 4 threads, op/s | 760 | 1,230 | 286 | 323 | 313 | 176 |
| Write 4 KiB files, 8 threads, op/s | 114 | 125 | 38 | 35 | 26 | 35 |
| Cold read of 4 KiB files, op/s | 408 | 275 | 187 | 39 | 24 | 12 |
| Cold `ls -la` of 500 files, ms | 29 | 79 | 26 | 701 | 837 | 1,000 |
| Rename a 64 MiB file, ms | 29 | 721 | 20 | 636 | 1,025 | 1,438 |
| Rename a folder of 100 files, ms | 52 | 3,919 | 47 | 3,692 | 3,655 | 1,705 |
| Delete 100 files, op/s | 49 | 51 | 34 | 52 | 70 | 76 |
| Mount process CPU, s | 2.9 | 3.0 | 8.1 | 6.1 | 8.3 | 9.2 |
| Mount process peak memory, MB | 74 | 77 | 264 | 18 | 18 | 17 |

s3fs uses much less memory, and deletes faster on servers that sync less. Sequential speeds changed by more than 3 times between sessions, so compare them with care.

## License

[Apache 2.0](LICENSE). Based on [subplanehq/s0](https://github.com/subplanehq/s0); its copyright and license notices are kept.
