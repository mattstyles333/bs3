<h1><img src="logo/logo.svg" alt="BS3" height="120"></h1>

**Fast S3 storage in one 8.2 MiB Apache 2.0 binary.** Swap it in for MinIO or Garage and your S3 clients keep working. Written in [Blood](https://github.com/anomalyco/blood).

- **Faster and leaner than MinIO:** up to **8.7× faster 4 KB reads** (36k op/s), **5.9× faster writes under load**, **73× faster listing** (54 ms for 20k keys), **4.2× lower read p99 during checkpoint saves** (43 ms) and **4.8× less peak RAM** (137 MiB), while durably syncing every write to disk. [See the numbers](#benchmarks).
- **Easy to move to:** S3 API, `MINIO_ROOT_*`, a built-in web console, and `bs3 migrate` to copy buckets from another S3 server (set up users and keys again).
- **A Linux filesystem included:** `bs3 mount` turns a bucket into a folder, on BS3 or any S3 server. On BS3 it is up to **54× faster than `s3fs-fuse`** on MinIO, with atomic server-side renames, a 16 ms cold `ls -la` of 500 files, and **3.6× less FUSE CPU**.
- **Static websites and CDN origin:** custom domains, CORS preflight, `Range`, `ETag`/`304`, and ready for Cloudflare Tunnel or proxied DNS.
- **Scales with no external database or coordinator:** one server, 3-node Raft HA, a stretched WAN cluster with zones, or active-active replication between sites.

BS3 builds on [**s0** by subplanehq](https://github.com/subplanehq/s0) (Apache 2.0): the object store is their work, BS3 adds to it, and s0's names (`S0_*`, `/s0/*`, the `s0` command, disk formats) keep working.

> **Pre-alpha: don't keep your only copy here.** Blood's crypto and TLS are **unaudited**: put Caddy (included) or your own proxy in front, and treat encryption at rest as a preview.
> Cluster tests have run only as several processes on one computer.

## Benchmarks

**Head to head with MinIO, Garage and `s3fs-fuse`:** same machine, 6 pinned cores, means of 2 interleaved rounds, zero errors. BS3 makes 3 `fdatasync` calls per 4 KiB PUT; MinIO makes 1, Garage by default 0. "×" is how many times better BS3 is.

### S3 store: BS3 vs MinIO & Garage

| Workload | BS3 | MinIO | Garage (no sync) | vs MinIO | vs Garage |
|---|---:|---:|---:|---:|---:|
| 4 KB GET, 64 connections (op/s) | **35,949** | 4,145 | 1,539 | **8.7×** | **23×** |
| 4 KB PUT, 256 connections (op/s) | **6,155** | 1,037 | 636 | **5.9×** | **9.7×** |
| Random range reads (op/s) | **10,414** | 1,286 | 355 | **8.1×** | **29×** |
| List 20,000 keys (ms) | **54** | 3,945 | 491 | **73×** | **9.1×** |
| Read 128 MiB shards (MB/s) | **1,438** | 809 | 317 | **1.8×** | **4.5×** |
| Save checkpoint, 8 writers (MB/s) | **485** | 336 | 145 | **1.4×** | **3.3×** |
| Read p99 during checkpoint (ms) | **43** | 181 | 29,792 | **4.2×** | **691×** |
| Peak server RAM (MiB) | **137** | 662 | 181 | **4.8×** | **1.3×** |
| Binary size (MiB) | **8.2** | 105 | 67 | **13×** | **8.2×** |

### Built-in FUSE mount: `bs3 mount` vs `s3fs-fuse`

A BS3 server adds atomic renames and faster listing; other servers get the standard S3 API, where `bs3 mount` still beats `s3fs` on MinIO in every row below except random reads.

| Workload | `bs3 mount` (BS3) | `bs3 mount` (MinIO) | `s3fs` (MinIO) | `s3fs` (Garage) | BS3 vs `s3fs`/MinIO |
|---|---:|---:|---:|---:|---:|
| Cold `ls -la`, 500 files (ms) | **16** | 106 | 327 | 281 | **20×** |
| Rename 64 MiB file (ms) | **12** | 366 | 403 | 438 | **34×** |
| Rename 100-file folder (ms) | **32** | 1,429 | 1,742 | 365 | **54×** |
| Cold 4 KB reads (op/s) | **1,134** | 368 | 61 | 18 | **18.5×** |
| Concurrent 4 KB writes, 8 threads (op/s) | 271 | **281** | 45 | 70 | **6.1×** |
| Random 16 KB reads, 4 threads (op/s) | **4,209** | 805 | 1,297 | 370 | **3.2×** |
| Sequential write, 64 MiB (MB/s) | **212** | 185 | 80 | 83 | **2.6×** |

BS3 is slower at single-file deletes and, against unsynced Garage, one-connection writes; details below.

<a id="test-setup"></a>
<details>
<summary>Full results, trade-offs and test setup</summary>

**More S3 results**

| Workload | BS3 | MinIO | Garage (no sync) | vs MinIO | vs Garage |
|---|---:|---:|---:|---:|---:|
| Read 4 KB records (op/s) | **17,929** | 2,962 | 1,531 | 6.1× | 12× |
| Read 115 KB images (op/s) | **4,894** | 1,734 | 1,015 | 2.8× | 4.8× |
| Write 115 KB images (op/s) | **671** | 620 | 471 | 1.08× | 1.4× |
| Write 128 MiB shards (MB/s) | **450** | 287 | 139 | 1.6× | 3.2× |
| Load 2 GiB model, 8 readers (MB/s) | **1,355** | 720 | 290 | 1.9× | 4.7× |
| 4 KB PUT, 1 connection (op/s) | 154 | 107 | **391** | 1.4× | 0.39× |

**More mount results**

| Workload | `bs3 mount` (BS3) | `bs3 mount` (MinIO) | `s3fs` (MinIO) | `s3fs` (Garage) | BS3 vs `s3fs`/MinIO |
|---|---:|---:|---:|---:|---:|
| Sequential read, 64 MiB (MB/s) | 419 | **433** | 242 | 177 | 1.7× |
| Delete 100 files (op/s) | 80 | **799** | 321 | 448 | 0.25× |
| Mount CPU total (s) | **0.80** | 0.95 | 2.88 | 2.81 | 3.6× |
| Mount peak RAM (MiB) | 75 | 78 | 18 | **17** | 0.24× |

**Trade-offs**

- On 1-connection 4 KB PUT, BS3 beats MinIO (154 vs 107 op/s, 1.4×) and beats unsynced Garage at 16+ connections (1,078 vs 726 op/s), while unsynced Garage is still faster on 1 connection (391 op/s) because it writes only to the page cache, with no `fsync`.
- `bs3 mount` uses more memory than `s3fs` for its read cache (75–78 MiB with `--cache-mb 64`; the default is 32) vs `s3fs`'s 18 MiB.
- Deleting single files is slower on synced BS3 (80 vs 321 op/s on `s3fs`/MinIO). On MinIO, `bs3 mount` deletes 2.5× faster than `s3fs` (799 vs 321 op/s), but its random 16 KB reads are slower (805 vs 1,297 op/s).

**Test setup**

- **Run:** 2026-12-29, quiet Linux x86_64 host (`loadavg 3.8–4.8`), ext4, loopback HTTP (no TLS or encryption), one copy of the data. Pinned to 6 idle CPU cores: 2 server and 4 client (S3); 2 server, 2 FUSE and 2 client (mount). `bs3 mount` ran with `--cache-mb 64 --attr-ttl 10 --workers 8`, `s3fs` with `stat_cache_expire=10`.
- **Method:** pure-Blood `bench.main` harness (dedicated OS threads, 1.1 MiB), 2 symmetric interleaved rounds (`BS3, MinIO, Garage` then reversed). The page cache was dropped with `posix_fadvise` between AI and mount phases. Zero errors and tight round-to-round agreement.
- **Versions and binary sizes:** BS3 (Blood 0.0.26, `22c5c37`, `--release --opt 3 --lto thin`, 8.2 MiB); MinIO `RELEASE.2026-12-21T00-09-29Z` (105 MiB); Garage 2.6.0 (LMDB, `replication_factor = 1`, 67 MiB); `s3fs-fuse` 1.93.
- **Durability** (checked with `strace`): BS3 does 3 `fdatasync` per 4 KiB PUT, more for some larger objects; MinIO on one drive does 1; Garage by default (`metadata_fsync = false`, `data_fsync = false`) does 0, and about 22 with both on.
- **Caveats:** one shared machine; no TLS, encryption, real network, multi-node cluster or long runs. Treat small gaps as noise.

</details>

## One machine

Needs Linux (x86-64-v3) and Blood 0.0.26.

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
- **Independent clusters, active-active:** set up S3 bucket replication in both directions. Give each server its site name (`--site` or `BS3_SITE`). Each site keeps writing while cut off. Conflicting writes and deletes are ordered by hybrid logical clock and site ID, so all sites pick the same winner, without loops. It is asynchronous: watch `bs3_replication_lag_ms` and `bs3_replication_pending`, as a lost site loses what it hadn't sent.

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
- `bs3 help` lists commands. `./check.sh` runs the unit tests; the S3, security and client tests are the `suite` binary (`blood build suite.main`, then `suite`; `suite --help` lists the parts).

## License

[Apache 2.0](LICENSE). Based on [subplanehq/s0](https://github.com/subplanehq/s0); its copyright and license notices are kept.
