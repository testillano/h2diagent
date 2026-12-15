# h2diagent Helm chart

Deploys a single Diameter peer whose core is **h2diagent**, a pure
**Diameter <-> HTTP/2 translator**.

## Pure translator by default (no companion h2agent)

By default (`h2agent.enabled=false`) the chart deploys **one container**: just the
gateway. h2diagent has **no embedded programming/provisioning engine** -- it only
translates. That engine lives in a separate **h2agent**, and whether an h2agent
needs to accompany the gateway depends on the Diameter role the gateway plays.

Historically the gateway and an h2agent looked inseparable, because the clean
design would have been to put the programming engine *inside* h2diagent; reusing
an h2agent as that engine was the pragmatic shortcut. In practice that coupling
only holds for one of two very different roles:

### The two roles of the companion h2agent (same name, opposite jobs)

* **MOCK brain -- justifies a sidecar.**
  When the gateway is a Diameter **SERVER** (PCRF-like), inbound Diameter must be
  *answered*, so the gateway needs a brain to decide the response. That brain is an
  h2agent acting as a **mock**, reached over `localhost`. Co-locating it as a
  **sidecar in this pod is natural** and is the only case that justifies the
  companion container. Enable it with `h2agent.enabled=true`.

* **DIRECTOR -- belongs in an EXTERNAL pod.**
  A real **director** is not "the gateway's brain": it is a **coordinator of hybrid
  HTTP/2 + Diameter flows**. It drives a chain whose steps are partly plain HTTP/2
  that *never touch the gateway* and partly Diameter that do. Its scope exceeds the
  gateway, so its natural home is a **separate pod**, not a sidecar of this chart.
  For a pure Diameter **CLIENT** / translator there is no inbound to answer and
  therefore **no companion h2agent is needed** here at all.

Because of this, the default is **no companion** (pure translator). Only the
server/PCRF mock-brain case turns the sidecar on.

## Values

| Key | Default | Meaning |
|-----|---------|---------|
| `h2agent.enabled` | `false` | Run the h2agent mock-brain as a sidecar in this pod (server/PCRF case). When `false`, the gateway is a single-container pure translator. |
| `h2agent.host` | `""` | External brain to dial (a Service DNS of an h2agent in another pod) when `enabled=false`. Empty = run with no brain (valid for a pure client/translator). |
| `h2agent.port` | `8000` | Traffic port of the external brain (used with `h2agent.host`). |
| `h2agent.connections` | `4` | HTTP/2 connections to the brain for the inbound requests (`--h2agent-connections`), each with its own thread, round-robin. |
| `role` | `server` | Diameter role: `server` (listen), `client` (dial), `both`. |
| `diameter.serverPort` | `3868` | Inbound Diameter listener (server/both; `0` disables). |
| `diameter.peerHost` / `peerPort` | `""` / `3868` | Remote peer dialed in client/both mode. |
| `diameter.connections` | `1` | Outbound connections to the peer (`--diameter-connections`, client/both). `N>1` = round-robin pool, TCP only. |
| `diameter.ioThreads` | `0` | Threads of those connections (`--diameter-io-threads`), each with its own io_context; `0` = the gateway default (one per connection, up to the workers). |
| `diameter.decodeAs` | `{}` | AVP name -> readable form of its inbound OctetString bytes (`--decode-as`, see the project README). Empty = hex. |
| `diameter.cer` / `diameter.cea` | `{}` / `{}` | Extra AVPs of the CER sent / the CEA answered (`--cer` / `--cea`), AVP name -> value in the gateway mapping (e.g. `Supported-Vendor-Id: [10415]`). The AVPs built from the options win (see the project README). |
| `diameter.serverLocalHost` / `clientLocalHost` | `0.0.0.0` / `""` | Listener / client local address(es); a comma separated list multihomes the SCTP association (see the project README). |
| `diameter.sctp.*` | `0` / `""` | SCTP path supervision: `heartbeatIntervalMs`, `pathMaxRetrans`, `primaryPeerAddress` (client). Kernel defaults when not given. |
| `diameter.timeoutMs` | `5000` | Transaction timeout (`--diameter-timeout-ms`); expired outbound requests get a 504. |
| `diameter.serverKey` / `serverCrt` / `serverCa` | `""` | Inbound Diameter TLS, alternative A: paths of files you provide (see [Diameter server TLS](#diameter-server-tls)). |
| `tls.secret` / `mountPath` / `ca` / `keyPassword` | `""` / `/etc/h2diagent/tls` / `false` / `false` | Inbound Diameter TLS, alternative B (recommended): a TLS secret (see [Diameter server TLS](#diameter-server-tls)). |
| `http2ServerPort` | `8005` | HTTP/2 server where an (external) director posts outbound triggers. Exposed in the Service as `http2-trigger`. |
| `http2ServerThreads` | `0` | Threads of that HTTP/2 server (`--http2-server-threads`); `0` = the gateway default (its worker threads). One thread caps the outbound traffic at one core. |
| `adminPort` | `8079` | Admin interface `/admin/v1` (health, peers, configuration, logging), Service `gw-admin`; the probes call `GET /admin/v1/health`. `0` disables it (TCP probes on `http2ServerPort`). |
| `prometheusPort` | `8085` | Gateway metrics port (Service `gw-metrics`). |

The gateway ports are the h2agent ones plus 5 (h2agent `8000` / `8074` / `8080`), so the gateway and an h2agent sidecar never collide in a pod.

The effective brain the gateway dials is:

* `enabled=true`  -> `localhost:h2agent.trafficPort` (sidecar);
* `enabled=false` + `host` set -> `host:port` (external pod);
* `enabled=false` + `host` empty -> no `--h2agent-host` passed (no brain).

## Diameter server TLS

The inbound Diameter listener (server/both roles, TCP only) can be secured with TLS and, for mutual TLS, verify the client certificates against a CA. The `h2diagent` process only reads files: the options `--diameter-server-key`, `--diameter-server-crt` and `--diameter-server-ca` take paths inside the container. A Kubernetes object holding the files (a config map, a secret) is therefore mounted as a volume, where each of its keys shows up as one file, and the options point to those files. The chart offers two alternatives, which cannot be combined (the chart refuses to render both).

How a secret (or a config map) reaches the process:

```
Secret key       File in the container          Option
tls.key ->       /etc/h2diagent/tls/tls.key ->  --diameter-server-key
tls.crt ->       /etc/h2diagent/tls/tls.crt ->  --diameter-server-crt
ca.crt ->        /etc/h2diagent/tls/ca.crt ->   --diameter-server-ca
key-password ->  (environment variable) ->      --diameter-server-key-password
```

The two alternatives side by side:

| | Alternative A: paths to your files | Alternative B (recommended): TLS secret |
|---|---|---|
| Where the files come from | A config map of yours (mounted by a wrapper chart) or the image | An existing secret, mounted read-only by the chart at `tls.mountPath` |
| What you set in the values | `diameter.serverKey`, `diameter.serverCrt` and, for mutual TLS, `diameter.serverCa` (paths) | `tls.secret` (its name); `tls.ca: true` for mutual TLS; `tls.keyPassword: true` for an encrypted key |
| Paths written in the values | Yes, every one | None: the chart derives them from `tls.mountPath` |
| Private key protection | In clear in the config map (anyone allowed to read config maps reads it) | A secret: RBAC can restrict it and it can be encrypted at rest |
| Encrypted key (password) | Not possible | `key-password` key of the secret, passed through an environment variable |
| Mutual TLS (client CA) | `diameter.serverCa` path | `ca.crt` key of the secret and `tls.ca: true` |
| Works with `kubectl create secret tls` / cert-manager | No | Yes (standard key names) |

TLS values of the chart:

| Value | Default | Meaning |
|-------|---------|---------|
| `diameter.serverKey` / `diameter.serverCrt` | `""` | Alternative A: paths of the server key and certificate (`--diameter-server-key` / `--diameter-server-crt`). |
| `diameter.serverCa` | `""` | Alternative A: path of the CA signing the client certificates (`--diameter-server-ca`, mutual TLS). Needs key and certificate. |
| `tls.secret` | `""` | Alternative B: name of an existing secret with the standard TLS keys. Empty = alternative A or no TLS. |
| `tls.mountPath` | `/etc/h2diagent/tls` | Alternative B: where the secret is mounted (read-only). |
| `tls.ca` | `false` | Alternative B: the secret has `ca.crt` -> `--diameter-server-ca` (mutual TLS). |
| `tls.keyPassword` | `false` | Alternative B: the secret has `key-password` -> `--diameter-server-key-password` (encrypted private key). |

**Alternative A: paths to files you provide.** Set `diameter.serverKey`, `diameter.serverCrt` and, for mutual TLS, `diameter.serverCa` to the paths of files that are already in the container (a config map of yours mounted by a wrapper chart, or files in the image). The chart passes those paths and nothing else. Simple, but a config map keeps the private key in clear (anyone allowed to read config maps reads it) and there is no way to give the key password.

**Alternative B (recommended): a TLS secret.** Set `tls.secret` to an existing secret with the standard TLS keys. The chart mounts it read-only at `tls.mountPath` (default `/etc/h2diagent/tls`) and passes the options itself, so no path is written in the values:

| Secret key | File in the container | Option | Needed |
|------------|------------------------|--------|--------|
| `tls.key` | `/etc/h2diagent/tls/tls.key` | `--diameter-server-key` | always |
| `tls.crt` | `/etc/h2diagent/tls/tls.crt` | `--diameter-server-crt` | always |
| `ca.crt` | `/etc/h2diagent/tls/ca.crt` | `--diameter-server-ca` | `tls.ca: true` (mutual TLS: verify the client certificates) |
| `key-password` | (not a file: an environment variable) | `--diameter-server-key-password` | `tls.keyPassword: true` (encrypted private key) |

These are the key names Kubernetes uses for its `kubernetes.io/tls` secrets (`tls.key`, `tls.crt`; `ca.crt` is the usual name for the CA, e.g. in cert-manager), so a secret created with `kubectl create secret tls` or issued by cert-manager works as it is. `tls.ca` and `tls.keyPassword` are explicit because the chart cannot look inside the secret when rendering: an option pointing to a missing key would stop the gateway at startup.

About the key password: an interactive prompt is not possible in a pod (no terminal), so the password is given as an option. With alternative B it is never written in the values nor in the pod spec (`kubectl get pod -o yaml` only shows `$(H2DIAGENT_DIAMETER_SERVER_KEY_PASSWORD)`): the chart takes it from the `key-password` key of the secret as an environment variable, which Kubernetes expands into the option when it starts the container. It is still visible in the process command line inside the container (`ps`, `/proc/1/cmdline`), for anyone allowed to `kubectl exec` into the pod.

Examples:

```bash
# Server TLS only (key and certificate):
$ kubectl create secret tls h2diagent-tls --key server.key --cert server.crt
$ helm install gw helm/h2diagent --set tls.secret=h2diagent-tls

# Mutual TLS with an encrypted key: the same key names, plus ca.crt and key-password
$ kubectl create secret generic h2diagent-tls \
    --from-file=tls.key=server.key --from-file=tls.crt=server.crt --from-file=ca.crt=ca.crt \
    --from-literal=key-password='<key password>'
$ helm install gw helm/h2diagent --set tls.secret=h2diagent-tls --set tls.ca=true --set tls.keyPassword=true
```

The chart also refuses to render a CA without the server key and certificate (`--diameter-server-ca` needs a TLS server), and `tls.ca` / `tls.keyPassword` without `tls.secret`, instead of deploying a pod that would not start. The outbound (client leg) TLS options are not exposed by the chart.

## Service

The Service always exposes the gateway's `http2-trigger` and `gw-admin` (and,
for a server, `diameter`, plus `gw-metrics` when metrics are enabled). The h2agent ports
(`http2-admin`, `http2-traffic`, `http-metrics`) are exposed **only** when
`h2agent.enabled=true`.

## Component test note

The component test (`ct-h2diagent`) runs each peer as a **monopod**
(`h2agent.enabled=true`) for convenience, with the h2agent playing the **mock**
role on the server peer and the **director** role on the client peer. That is a CT
convenience over `localhost`, not the chart default; see `ct-h2diagent/values.yaml`.
