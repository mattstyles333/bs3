<h1><img src="logo/logo.svg" alt="BS3" height="120"></h1>

**Fast S3 storage in one 8.7 MiB Apache 2.0 binary.** Swap it in for MinIO or Garage and your S3 clients keep working. Written in [Blood](https://github.com/anomalyco/blood).

- **Faster and leaner than MinIO:** up to **11× faster reads**, **12× faster listing**, **47× lower read p99 under write load** and **5× less peak RAM**, while durably syncing every write to disk. [See the numbers](#benchmarks).
- **Easy to move to:** S3 API, `MINIO_ROOT_*`, a built-in web console, and `bs3 migrate` to copy buckets from another S3 server (set up users and keys again).
- **A Linux filesystem included:** `bs3 mount` turns a bucket into a folder, on BS3 or any S3 server. On BS3 it is up to **41× faster than `s3fs-fuse`** on MinIO, with atomic server-side renames and a 19 ms `ls -la` of 500 files.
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
| 4 KB GET, 64 connections (op/s) | **9,982** | 2,715 | 1,347 | **3.7×** | **7.4×** |
| 4 KB PUT, 256 connections (op/s) | **2,219** | 516 | 261 | **4.3×** | **8.5×** |
| Random range reads (op/s) | **6,907** | 621 | 313 | **11×** | **22×** |
| List 20,000 keys (s) | **0.57** | 6.72 | 0.94 | **12×** | **1.7×** |
| Read 128 MiB shards (MB/s) | **736** | 324 | 213 | **2.3×** | **3.5×** |
| Save checkpoint, 8 writers (MB/s) | **376** | 152 | 121 | **2.5×** | **3.1×** |
| Read p99 during checkpoint (ms) | **164** | 7,715 | 83,416 | **47×** | **509×** |
| Peak server RAM (MiB) | **161** | 816 | 314 | **5.1×** | **2.0×** |
| Binary size (MiB) | **8.7** | 105 | 67 | **12×** | **7.8×** |

### Built-in FUSE mount: `bs3 mount` vs `s3fs-fuse`

A BS3 server adds atomic renames and faster listing; other servers get the standard S3 API, where `bs3 mount` still beats `s3fs` on MinIO in every row below except random reads.

| Workload | `bs3 mount` (BS3) | `bs3 mount` (MinIO) | `s3fs` (MinIO) | `s3fs` (Garage) | BS3 vs `s3fs`/MinIO |
|---|---:|---:|---:|---:|---:|
| Cold `ls -la`, 500 files (ms) | **19** | 181 | 443 | 720 | **24×** |
| Rename 64 MiB file (ms) | **29** | 582 | 743 | 965 | **25×** |
| Rename 100-file folder (ms) | **67** | 2,095 | 2,762 | 1,364 | **41×** |
| Cold 4 KB reads (op/s) | **469** | 232 | 41 | 12 | **11×** |
| Concurrent 4 KB writes, 8 threads (op/s) | 126 | **132** | 33 | 31 | **3.8×** |
| Random 16 KB reads, 4 threads (op/s) | **1,571** | 461 | 714 | 170 | **2.2×** |
| Sequential write, 64 MiB (MB/s) | 101 | **118** | 61 | 36 | **1.7×** |

BS3 is slower at single-file deletes and, against unsynced Garage, one-connection writes; details below.

<a id="test-setup"></a>
<details>
<summary>Full results, trade-offs and test setup</summary>

**More S3 results**

| Workload | BS3 | MinIO | Garage (no sync) | vs MinIO | vs Garage |
|---|---:|---:|---:|---:|---:|
| Read 4 KB records (op/s) | **11,971** | 1,599 | 1,503 | 7.5× | 8.0× |
| Read 115 KB images (op/s) | **3,305** | 996 | 928 | 3.3× | 3.6× |
| Write 115 KB images (op/s) | **416** | 272 | 244 | 1.5× | 1.7× |
| Write 128 MiB shards (MB/s) | **212** | 102 | 60 | 2.1× | 3.6× |
| Load 2 GiB model, 8 readers (MB/s) | **790** | 491 | 185 | 1.6× | 4.3× |
| 4 KB PUT, 1 connection (op/s) | 69 | 73 | **280** | 0.95× | 0.25× |

**More mount results**

| Workload | `bs3 mount` (BS3) | `bs3 mount` (MinIO) | `s3fs` (MinIO) | `s3fs` (Garage) | BS3 vs `s3fs`/MinIO |
|---|---:|---:|---:|---:|---:|
| Sequential read, 64 MiB (MB/s) | 175 | **226** | 170 | 77 | 1.03× |
| Delete 100 files (op/s) | 40 | **317** | 189 | 105 | 0.21× |
| Mount CPU total (s) | 1.6 | **1.3** | 3.9 | 5.5 | 2.4× |
| Mount peak RAM (MiB) | 83 | 74 | 18 | **18** | 0.21× |

**Trade-offs**

- With few connections, 4 KB writes are no big win: on one, BS3 is about even with MinIO (at 16 connections 488 vs 426 op/s). Garage's default is faster on one because it writes only to the page cache, with no `fsync`.
- `bs3 mount` uses more memory than `s3fs` for its read cache (74–83 MiB with `--cache-mb 64`; the default is 32).
- Deleting single files is slower on BS3, which syncs every delete to disk. On MinIO, `bs3 mount` deletes 1.7× faster than `s3fs`, but its random reads are slower (461 vs 714 op/s).

**Test setup**

- **Run:** 2026-12-27, one Linux x86_64 host, ext4, loopback HTTP (no TLS or encryption), one copy of the data. Pinned to 6 quiet CPU cores: 2 server and 4 client (S3); 2 server, 2 FUSE and 2 client (mount). `bs3 mount` ran with `--cache-mb 64 --attr-ttl 10 --workers 8`, `s3fs` with `stat_cache_expire=10`.
- **Method:** 2 interleaved rounds, BS3, MinIO, Garage and then reversed. The page cache was dropped with `posix_fadvise` between phases of the large-object and mount tests. No errors in any run.
- **Versions and binary sizes:** BS3 (Blood 0.0.25, `--release --opt 3 --lto thin`, 8.7 MiB); MinIO `RELEASE.2026-12-21T00-09-29Z` (105 MiB); Garage 2.6.0 (LMDB, `replication_factor = 1`, 67 MiB); `s3fs-fuse` 1.93.
- **Durability** (checked with `strace`): BS3 does 3 `fdatasync` per 4 KiB PUT, more for some larger objects; MinIO on one drive does 1; Garage by default (`metadata_fsync = false`, `data_fsync = false`) does 0, and about 22 with both on.
- **Caveats:** one shared machine; no TLS, encryption, real network, multi-node cluster or long runs. The two rounds sometimes differed by more than 4×, so treat small gaps as noise.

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
