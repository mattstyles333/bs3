<h1><img src="logo/logo.svg" alt="BS3 (s0 logo)" height="120"></h1>

**BS3** is a fast, lightweight S3-compatible object store in one binary, written in [Blood](https://github.com/anomalyco/blood), with a built-in FUSE mount. It aims to be a drop-in replacement for Garage and MinIO.

BS3 is a fork of [**s0** by subplanehq](https://github.com/subplanehq/s0), under the Apache License 2.0. The object store is their work; BS3 adds to it. Names from s0 (`S0_*`, `/s0/*`, the `s0` command, disk formats) keep working.

> **Pre-alpha. Don't keep your only copy of anything here.** Blood's cryptography and TLS are **unaudited**: put Caddy (included) or your own proxy in front, and treat encryption at rest as a preview. Cluster tests have run as several processes on one computer, not on separate machines.

**Status of the BS3 additions:** website hosting, custom domains, WAN timings, HLC active-active replication and `bs3 mount` are being wired in for 0.3.0. Until then, `--web-domain`, `--wan` and `mount` may not exist in your build (`bs3 server --help`).

## One machine

Needs Linux (x86-64-v3) and Blood 0.0.22.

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

## Static websites

Put a website configuration on a bucket (S3 `?website`: index and error documents, redirects, routing rules):

```sh
aws --endpoint-url https://s3.example.com s3 website s3://site --index-document index.html --error-document 404.html
```

Set `BS3_WEB_DOMAIN=web.example.com` (the server's `--web-domain`) and point `*.web.example.com` at BS3: bucket `site` is at `https://site.web.example.com`. For a custom domain, map it to the bucket and list it in `BS3_CUSTOM_DOMAINS`; Caddy then gets its certificate on first use. See the comments in [Caddyfile.website](deploy/Caddyfile.website). A website is public to whoever can reach it.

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

These are the upstream s0 measurements. BS3 has not re-run them.

Measured on 2026-12-24 on one shared cloud machine: 2 cores for the server, one virtual disk, one copy of the data, no TLS. **Only gaps of 2 times or more count.** Every system synced each write before confirming it.

s0 led in all 13 results, by 2 times or more in 12 of them. The other one is reading whole 128 MiB objects, at 1.8 times the speed of RustFS.

<details>
<summary>All 13 results, with SeaweedFS</summary>

| | s0 | RustFS 1.1.0 | SeaweedFS 4.59 |
|---|---|---|---|
| 4 KB PUT/s, 64 connections | **17,472** | 2,395 | 2,320 |
| 4 KB PUT p99 | **7.1 ms** | 49.8 ms | 54.1 ms |
| 4 KB GET/s, 64 connections | **71,182** | 6,120 | 6,189 |
| 4 KB GET p99 | **2.0 ms** | 21.9 ms | 23.0 ms |
| Random ranges of 6 to 49 KB, per second | **22,485** | 2,613 | 3,282 |
| List 20,000 keys | **0.14 s** | 1.45 s | 0.50 s |
| Read whole 128 MiB objects | 2,964 MB/s | 1,634 MB/s | 1,149 MB/s |
| Save a checkpoint, 8 writers | **1,298 MB/s** | 591 MB/s | 240 MB/s |
| Load a 2 GiB model | **2,719 MB/s** | 1,196 MB/s | 830 MB/s |
| Small read p99 during a checkpoint | **26 ms** | 383 ms | 3,065 ms |
| Small read p99 with 2,000 slow uploads open | **2.5 ms** | 3,775 ms | 8,585 ms |
| First read after a crash | **0.17 s** | 0.59 s | 18.5 s |
| Peak memory, 4 KB load | **155 MB** | 408 MB | 671 MB |

Medians of three rounds in turns. Bold marks a lead of 2 times or more over both others. Not measured: several machines, TLS, encryption, real drives, long runs.

</details>

To run it again you need root, 4 cores, 25 GB of free disk, Docker, Go, gcc, `libisal-dev` and `libssl-dev`:

```sh
bench/setup.sh /tmp/b
for r in 1 2 3; do
  for s in s0 rustfs seaweedfs; do bench/run.sh /tmp/b out $r $s; done
  bench/run.sh /tmp/b out $r c upload
done
bench/report.py out
```

## License

[Apache 2.0](LICENSE). Based on [subplanehq/s0](https://github.com/subplanehq/s0); its copyright and license notices are kept.
