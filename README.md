<h1><img src="logo/logo.svg" alt="BS3" height="120"></h1>

**BS3** is a fast, lightweight S3-compatible object store in one binary, written in [Blood](https://github.com/anomalyco/blood), with a built-in FUSE mount. It aims to be a drop-in replacement for Garage and MinIO.

BS3 is a fork of [**s0** by subplanehq](https://github.com/subplanehq/s0), under the Apache License 2.0. The object store is their work; BS3 adds to it. Names from s0 (`S0_*`, `/s0/*`, the `s0` command, disk formats) keep working.

> **Pre-alpha. Don't keep your only copy of anything here.** Blood's cryptography and TLS are **unaudited**: put Caddy (included) or your own proxy in front, and treat encryption at rest as a preview. Cluster tests have run as several processes on one computer, not on separate machines.

## Benchmarks

**Is BS3 faster? In our single-machine tests, mostly yes:** small, range, image and shard reads were 2.3×–11× faster than MinIO (model loads and checkpoint restore about 1.5×–1.7×), and `bs3 mount` listed directories 24×–39× faster than `s3fs`. Where it isn't, we say so below. Figures are means of 2 rounds with no errors; [test setup and caveats](#test-setup).

### S3 object store: BS3 vs MinIO & Garage

- **Reads:** **3×–11× faster than MinIO** on small, range and image reads, and 2.3× on 128 MiB shards. **3.5×–22× faster than Garage** across the same reads.
- **Writes under load:** **1.5×–4.3× faster than MinIO** and **1.7×–8.5× faster than Garage** (many concurrent 4 KB writes, images and large objects), while syncing more: BS3 does 3 `fdatasync` per 4 KiB PUT, MinIO 1, Garage by default 0.
- **Listing and tail latency:** **12× faster than MinIO** at listing 20,000 keys (0.57 s vs 6.7 s), and **47× lower read p99 while a checkpoint is being written** (164 ms vs 7.7 s; Garage 83 s).
- **Footprint:** **5× less peak memory and a 12× smaller binary** than MinIO (161 MiB vs 816 MiB peak RAM under the large-object load; 8.7 MiB vs 106 MiB binary).

"vs" columns say how many times better BS3 is: more throughput, or less time, latency or memory.

| Workload | BS3 | MinIO | Garage (no sync) | vs MinIO | vs Garage |
|---|---:|---:|---:|---:|---:|
| 4 KB GET, 64 connections (op/s) | **9,982** | 2,715 | 1,347 | 3.7× | 7.4× |
| 4 KB PUT, 256 connections (op/s) | **2,219** | 516 | 261 | 4.3× | 8.5× |
| Read 4 KB records (op/s) | **11,971** | 1,599 | 1,503 | 7.5× | 8.0× |
| Random range reads (op/s) | **6,907** | 621 | 313 | 11× | 22× |
| Read 115 KB images (op/s) | **3,305** | 996 | 928 | 3.3× | 3.6× |
| Write 115 KB images (op/s) | **416** | 272 | 244 | 1.5× | 1.7× |
| List 20,000 keys (s) | **0.57** | 6.72 | 0.94 | 12× | 1.7× |
| Read 128 MiB shards (MB/s) | **736** | 324 | 213 | 2.3× | 3.5× |
| Write 128 MiB shards (MB/s) | **212** | 102 | 60 | 2.1× | 3.6× |
| Save checkpoint, 8 writers (MB/s) | **376** | 152 | 121 | 2.5× | 3.1× |
| Load 2 GiB model, 8 readers (MB/s) | **790** | 491 | 185 | 1.6× | 4.3× |
| Read p99 during checkpoint (ms) | **164** | 7,715 | 83,416 | 47× | 509× |
| Peak server RAM (MiB) | **161** | 816 | 314 | 5.1× | 2.0× |

**Trade-off:** with few connections, 4 KB writes are no big win. On one connection BS3 is about even with MinIO (69 vs 73 op/s; at 16 connections 488 vs 426), while Garage's default reaches 280 op/s on one connection because it writes only to the page cache, with no `fsync`.

### Built-in FUSE mount: `bs3 mount` vs `s3fs-fuse`

`bs3 mount` shows a bucket as a normal Linux directory: it uses BS3's faster listing and rename endpoints automatically on BS3, and the standard S3 API on other servers such as MinIO or Garage.

With BS3 behind it, against `s3fs` on MinIO or Garage:

- **24×–39× faster `ls -la`** (19 ms vs 443 ms and 720 ms) and **20×–41× faster renames** (29 ms for a 64 MiB file, 67 ms for a 100-file folder: an atomic rename on the server, not copy and delete). A smaller 16 MiB file renames 13× faster than on MinIO and 3.1× faster than on Garage (21 ms vs 283 ms and 66 ms).
- **11×–38× faster small reads**, about **4× faster concurrent small writes**, **2.2×–9.3× faster random 16 KB reads** and **1.7×–2.8× faster 64 MiB writes**, using **2.4×–3.4× less CPU**.

With the same MinIO server behind both, `bs3 mount` still beats `s3fs` by **5.7×** on cold small reads, **4.0×** on concurrent small writes, **2.4×** on `ls`, **1.9×** on 64 MiB writes and **1.3×** on 64 MiB reads.

| Workload | `bs3 mount` (on BS3) | `bs3 mount` (on MinIO) | `s3fs` (on MinIO) | `s3fs` (on Garage) | BS3 vs `s3fs` on MinIO |
|---|---:|---:|---:|---:|---:|
| Sequential read, 64 MiB (MB/s) | 175 | **226** | 170 | 77 | 1.03× |
| Sequential write, 64 MiB (MB/s) | 101 | **118** | 61 | 36 | 1.7× |
| Random 16 KB reads, 4 threads (op/s) | **1,571** | 461 | 714 | 170 | 2.2× |
| Cold 4 KB reads (op/s) | **469** | 232 | 41 | 12 | 11× |
| Concurrent 4 KB writes, 8 threads (op/s) | 126 | **132** | 33 | 31 | 3.8× |
| Cold `ls -la`, 500 files (ms) | **19** | 181 | 443 | 720 | 24× |
| Rename 64 MiB file (ms) | **29** | 582 | 743 | 965 | 25× |
| Rename 100-file folder (ms) | **67** | 2,095 | 2,762 | 1,364 | 41× |
| Delete 100 files (op/s) | 40 | **317** | 189 | 105 | 0.21× |
| Mount CPU total (s) | 1.6 | **1.3** | 3.9 | 5.5 | 2.4× |
| Mount peak RAM (MiB) | 83 | 74 | 18 | **18** | 0.21× |

**Trade-off:** `bs3 mount` uses more memory than `s3fs` (74–83 MiB with `--cache-mb 64`; the default is 32) for its read cache. Deleting single files is slower on BS3 (40 op/s), which syncs every delete to disk; on MinIO, `bs3 mount` deletes 1.7× faster than `s3fs`, but its random reads there are slower (461 vs 714 op/s).

<a id="test-setup"></a>
<details>
<summary>Test setup, durability and caveats</summary>

- **Run:** 2026-12-27, one Linux x86_64 host, ext4, loopback HTTP (no TLS or encryption), one copy of the data. Pinned to 6 quiet CPU cores: 2 server and 4 client (S3); 2 server, 2 FUSE and 2 client (mount). `bs3 mount` ran with `--cache-mb 64 --attr-ttl 10 --workers 8`, `s3fs` with `stat_cache_expire=10`.
- **Method:** 2 interleaved rounds, BS3, MinIO, Garage and then reversed. The page cache was dropped with `posix_fadvise` between phases of the large-object and mount tests. No errors in any run.
- **Versions and binary sizes:** BS3 (Blood 0.0.25, `--release --opt 3 --lto thin`, 8.7 MiB); MinIO `RELEASE.2026-12-21T00-09-29Z` (106 MiB); Garage 2.6.0 (LMDB, `replication_factor = 1`, 68 MiB); `s3fs-fuse` 1.93.
- **Durability** (checked with `strace`): BS3 does 3 `fdatasync` per 4 KiB PUT, more for some larger objects; MinIO on one drive does 1; Garage by default (`metadata_fsync = false`, `data_fsync = false`) does 0, and about 22 with both on.
- **Caveats:** one shared machine; no TLS, encryption, real network, multi-node cluster or long runs. The two rounds sometimes differed by more than 4×, so treat small gaps as noise.

</details>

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

## License

[Apache 2.0](LICENSE). Based on [subplanehq/s0](https://github.com/subplanehq/s0); its copyright and license notices are kept.
