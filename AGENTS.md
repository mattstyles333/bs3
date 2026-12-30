# BS3

S3-compatible object store plus a built-in FUSE mount, in one Blood binary. Apache 2.0 fork of
[subplanehq/s0](https://github.com/subplanehq/s0). Drop-in Garage/MinIO replacement. Pre-alpha.

## Layout (`src/<part>`, auto-discovered by `workspace.blood`)
- `server` entrypoint (`server.main`), threads, settings; `cli` commands.
- `web`, `s3`, `auth`, `iam`, `bucket` (bucket settings, websites): the S3 gateway.
- `raft`, `wal`, `meta`, `control`, `place`: metadata log, cluster state, placement.
- `blob`, `disk`, `coding`, `repair`, `gc`: object data.
- `replicate`, `notify`, `lifecycle`, `migrate`, `crypt`: background work.
- `observe` health, metrics (`/bs3/*`, `/s0/*`, `/minio/health/*`), audit log.
- `fuse` (/dev/fuse protocol), `bs3fs` (virtual filesystem), `fsapi` (`/bs3/fs/v1/*`): the mount.
- `base` shared types and messages; `fake`, `sim`, `crash` test harnesses.
- `deploy/` images, Caddy, Compose, systemd, Kubernetes. `tests/` S3 and client tests.

## Checks (Blood 0.0.28, do not upgrade without a plan)
- Fast: `deploy/check-quick.sh` (`blood check` + `blood lint` + `bandage`; errors fail, old warnings don't). Pre-push via prek.
- Bandage `v0.3.0`: `bandage .` (tuned in `bandage.toml`; `bandage trace --cut <sym>` checks dead code before removing it; `bandage lint --fix --dry-run .` previews safe lint fixes).
- Release: `./check.sh` (all tests and build). CI (`.github/workflows/ci.yml`) checks and builds.
- No new tests except for price or tax sums.

## Deploy
`deploy/build.sh` makes the image and package; see `deploy/README.md`. Kubernetes: `deploy/kubernetes/bs3-*.yaml`.

## Hard rules
- `upstream` is fetch-only. Never push, open PRs or issues there.
- Keep `LICENSE` and the attribution to `subplanehq/s0`.
- Never expose Blood's TLS: it is unaudited. TLS ends at Caddy or your edge proxy; bs3 listens on loopback.
- Stay compatible with s0 disk and wire formats, `MINIO_ROOT_*`, `S0_*` and `/s0/*`.
- New behaviour is off by default.

## Gotchas
- The server reads `S0_METRICS_TOKEN`; the container maps `BS3_METRICS_TOKEN` onto it.
- Metric stats with labels travel as `kind|labels` names: build them with `src/observe/stats.blood`.
