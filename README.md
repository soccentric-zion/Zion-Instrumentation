# Zion-Instrumentation

## Overview

Zion-Instrumentation is the C++17 on-device software management and observability suite for Zion on AMD Zynq UltraScale+ (KV260 and KR260). Its hub daemon, istate, serves nine spoke daemons such as networking, monitoring, alarms, OTA and backup.

## How it fits

![How Zion-Instrumentation fits in](docs/diagrams/system.drawio.svg)

Zion-Configuration is a client of istate over a Unix socket; the ota daemon drives Zion-OTA-Agent over a Unix socket; istate connects to Zion-HQ over gRPC with TLS. meta-zion builds it, and automated_test_and_validation_agent runs its test suite.

## Getting started

See [Getting started](docs/getting-started.md).

Background and reference: [docs/overview.md](docs/overview.md).

## License

Dual licensed: AGPL-3.0-only (see [LICENSE](LICENSE)), or a production license for closed-source products (contact info@soccentric.com). Third-party code keeps its own license.
