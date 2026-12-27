# Getting started with Zion-Instrumentation

## Prerequisites

- Docker usable without sudo, and Make (`make setup` checks this and adds the buildx and compose plugins).

## Build

```bash
make build
```

## Run

On a device the daemons are installed by meta-zion and run as systemd units (`system/systemd/`).

## Test

```bash
make test           # build, proto checks and CTest
make test-hq        # against the real Zion-HQ gateway
make test-device
make test-network
```

## Troubleshooting

No known issues recorded.
