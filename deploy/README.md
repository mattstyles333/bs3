# Installing BS3

BS3 is a fork of [s0](https://github.com/subplanehq/s0) (Apache 2.0). Service, file and `S0_*` names below are still s0's, and work. The images are tagged `bs3:0.1.0` and `s0:0.1.0`.

Containers also take `BS3_METRICS_TOKEN`, `BS3_ZONE`, `BS3_WEB_DOMAIN` (switches to `Caddyfile.website`), `BS3_WEB_TLS`, `BS3_CUSTOM_DOMAINS`, `BS3_CUSTOM_TLS_ISSUER`, `BS3_WAN` and `BS3_CADDYFILE` (the proxy's configuration file in place of the built-in choice, such as `/etc/s0/Caddyfile.cloudflare`). All are off unless set.

For Kubernetes with the BS3 names, use `kubernetes/bs3-single.yaml`, `bs3-cluster.yaml` or `bs3-multisite.yaml`, with secrets `bs3-root`, `bs3-keys`, `bs3-tls` in place of the `s0-` ones below, and optionally `kubectl create secret generic bs3-metrics --from-literal=token=$(openssl rand -hex 24)`.

s0 is a preview, and nothing is published yet, so build the packages first. This needs Blood 0.0.25 and Docker:

```sh
deploy/build.sh     # the image s0:0.1.0 and .blood/deploy/s0-0.1.0-linux-x86_64.tar.gz
```

Clients connect over HTTPS to a proxy (Caddy) that comes with s0, because Blood's own TLS isn't audited.

## Serving static files via Cloudflare

First give the bucket a website configuration (see the main [README](../README.md#static-websites-including-cloudflare)). Then pick one way in.

Cloudflare's free Universal certificate covers `example.com` and `*.example.com`, not `*.web.example.com`. For bucket names two levels down, order an advanced certificate, or use one-level custom domains (`bs3 domain set cdn.example.com site`). Cloudflare also limits the size of an uploaded request (100 MB on the free plan), so send large uploads to BS3 another way, or in smaller parts.

### Cloudflare Tunnel

No inbound port is open and no certificate is needed on the machine.

```sh
bs3 server --data /mnt/disk1 --listen 127.0.0.1:9000 --proxy 127.0.0.1 --web-domain web.example.com
```

```yaml
# /etc/cloudflared/config.yml
tunnel: TUNNEL_ID
credentials-file: /etc/cloudflared/TUNNEL_ID.json
ingress:
  - hostname: cdn.example.com
    service: http://127.0.0.1:9000
  - hostname: "*.web.example.com"
    service: http://127.0.0.1:9000
  - service: http_status:404
```

`cloudflared tunnel route dns TUNNEL_ID cdn.example.com` makes the DNS record. Leave the Host header as it is: BS3 picks the bucket from it. A tunnel hostname reaches the whole server on port 9000: any name that is not a website gets the S3 API, which still asks for signed requests unless a policy allows anonymous ones.

### Proxied DNS, Full (strict), with Caddy

Make a proxied (orange cloud) DNS record to the machine, set SSL/TLS to **Full (strict)**, and create an Origin CA certificate that covers the names. Put it in a folder that user 10001 can read. Then in `deploy/.env`:

```sh
S0_PUBLISH=0.0.0.0:443
BS3_WEB_DOMAIN=web.example.com
S0_TLS="/certs/origin.pem /certs/origin.key"       # the S3 name
BS3_WEB_TLS="/certs/origin.pem /certs/origin.key"  # websites and custom domains
```

`compose.yaml` passes neither `BS3_CADDYFILE` nor a certificate folder, so add both in `compose.override.yaml`:

```yaml
services:
  s0:
    environment:
      BS3_CADDYFILE: /etc/s0/Caddyfile.cloudflare
    volumes:
      - ./certs:/certs:ro
```

[Caddyfile.cloudflare](Caddyfile.cloudflare) takes the client's address from `Cf-Connecting-Ip`, from Cloudflare's addresses only. It serves custom domains with the same certificate, so `BS3_CUSTOM_DOMAINS` is not used; the certificate must name them. Bypass Cloudflare's cache for the S3 name: Cloudflare can change headers that a signature covers, so use a DNS-only record with a public certificate for S3 clients that run into that or the upload limit.

Allow port 443 only from [Cloudflare's addresses](https://www.cloudflare.com/ips/): an Origin CA certificate is not trusted by browsers that go around Cloudflare. To use public certificates instead, leave `BS3_CADDYFILE` unset: `Caddyfile.website` then gets them for custom domains over ACME.

Cloudflare caches by file name extension and follows `Cache-Control`. Set it on upload (`aws s3 cp --cache-control "public, max-age=3600"`), and purge Cloudflare's cache after you replace a file with a long lifetime.

## Back up the encryption key

s0 seals all users' secret keys with a key file. **Copy it to a safe place away from the cluster and from backups of the data. If it is lost, those secret keys are lost too, and so are objects you chose to encrypt.**

| Install | Key file |
|---|---|
| systemd | `/etc/s0/keys` |
| Container | `/var/lib/s0/keys`. `docker compose down -v` deletes it |
| Kubernetes | The secret `s0-keys`, which you make yourself |

Every machine of a cluster needs the same file. With a missing or wrong one, s0 doesn't start: put the right one back. If it is gone for good, see `s0 help encryption`.

## One machine

**Linux with systemd.** Needs a processor from about 2013 or newer and glibc 2.34. Give each data folder a disk of its own.

```sh
tar xzf s0-0.1.0-linux-x86_64.tar.gz && cd s0-0.1.0-linux-x86_64
sudo ./install.sh --data /mnt/disk1 --data /mnt/disk2 --address s3.example.lan
```

Clients have to trust `/etc/s0/ca.crt`. Settings are in `/etc/s0/s0.env`, the root key in `/etc/s0/root.env`. To upgrade, run the new package's `install.sh` without options. `--help` shows the rest, such as your own certificate.

**Docker Compose.** Serves `https://localhost:9443`, to this machine only.

```sh
cd deploy && docker compose up -d
docker compose logs s0                 # shows the root key, once
(umask 077; docker compose exec -T s0 cat /var/lib/s0/keys > s0-keys.backup)
docker compose cp s0:/var/lib/s0/caddy/pki/authorities/local/root.crt ca.crt
AWS_CA_BUNDLE=ca.crt aws --endpoint-url https://localhost:9443 s3 mb s3://first
```

Settings go into `.env`: `S0_NAME` (the name clients use), `S0_PUBLISH=0.0.0.0:9443` (opens it to the network), `S0_DATA` (a folder that belongs to user 10001), `S0_TLS` (`internal`, an e-mail address for Let's Encrypt, or the paths of a certificate and its key inside the container), and `MINIO_ROOT_USER` with `MINIO_ROOT_PASSWORD`.

## Three machines

Use a private network. Port 9001 must be open between the machines, and only there. Give each two or more disks: if every machine has only one and all fail at once, confirmed changes are lost.

```sh
# machine 1
sudo ./install.sh --data /mnt/disk1 --data /mnt/disk2 --address 10.0.0.1 --internal 10.0.0.1
sudo sh -c 'set -a; . /etc/s0/root.env; s0 token create --count 2'
# copy /etc/s0/keys to machines 2 and 3 as /root/s0-keys. On each, with its own address:
sudo ./install.sh --data /mnt/disk1 --data /mnt/disk2 --address 10.0.0.2 --internal 10.0.0.2 --join TOKEN --keys /root/s0-keys
sudo rm /root/s0-keys
# machine 1: wait until this says that any one machine may be lost
sudo sh -c 'set -a; . /etc/s0/root.env; s0 status'
```

Every machine serves clients, so put a load balancer in front or give clients all addresses. Each machine has its own `ca.crt`, and clients need all of them. Upgrade one machine at a time, and go on once `s0 status` is fine.

To try a cluster on one computer, set `MINIO_ROOT_USER`, `MINIO_ROOT_PASSWORD` and `S0_BOOTSTRAP_SECRET` (16 random characters or more) in `deploy/.env`, then run `docker compose -f compose.cluster.yaml up -d` there.

## Kubernetes

Put the image where your nodes can pull it, and change `image:` in the file you use. Then make the secrets:

```sh
(umask 077; printf 's0-keys 1\ns0 1 raw %s\n' "$(openssl rand -base64 32)" > keys)    # only once: old volumes need the old file
kubectl create secret generic s0-keys --from-file=keys                                  # then move the file to a safe place
kubectl create secret generic s0-root --from-literal=user=NAME --from-literal=password=SECRET \
    --from-literal=bootstrap=$(openssl rand -hex 16)
```

- **One machine:** `kubectl apply -f deploy/kubernetes/s0.yaml`. Clients use `https://s0.default.svc.cluster.local`.
- **Three machines on three nodes:** first `kubectl create secret tls s0-tls --cert=tls.crt --key=tls.key`, with a certificate for the name `s0`. Then `kubectl apply -f deploy/kubernetes/cluster.yaml`. Clients use `https://s0`.
