# VaultV2 local demo

The demo starts four B3 test nodes and four FlowMesh seats on one computer.
It creates throwaway wallets, generates test coins locally, and keeps network
traffic on your computer. It uses a single checkout and build directory.

## Download a GitHub Actions build

Open a run of [Rebirth VaultV2 preview builds](https://github.com/B3-Coin/B3-CoinV2/actions/workflows/rebirth-vaultv2-preview.yml).
Under **Artifacts**, choose the `rebirth-vaultv2-` download for your platform.
Choose macOS arm64 for Apple Silicon, macOS x86_64 for an Intel Mac, or
Windows x86_64. The macOS builds require macOS 15 or later.
Extract the GitHub download, then extract the preview ZIP inside it.
`BUILD-INFO.json` records the source commit and the hashes of the bundled tools.

With Python 3.10 or later, open a terminal in the extracted preview folder and run:

```sh
python3 -B run-demo.py
```

On Windows, use `python -B run-demo.py` from PowerShell.

## Get the source

```sh
git clone --single-branch --branch rebirth-integration https://github.com/B3-Coin/B3-CoinV2.git b3-vaultv2-demo
cd b3-vaultv2-demo
git rev-parse --short HEAD
```

## Install the build tools

On macOS, use the [Xcode Command Line Tools and Homebrew](build-osx.md#preparation).
Let CMake select the OpenSSL version installed alongside Homebrew's Libevent.

```sh
brew install cmake boost pkgconf libevent python
```

On Linux, use the [build requirements for your distribution](build-unix.md#linux-distribution-specific-instructions).
For example, on Ubuntu 24.04 install the toolchain and the wallet and TLS dependencies.

```sh
sudo apt-get install build-essential cmake pkgconf python3 libboost-dev libevent-dev libssl-dev libsqlite3-dev
```

## Build and run

Build from the checkout root in a fresh build directory. The first build
compiles the B3 node and the FlowMesh tools.

```sh
cmake -S . -B build-vaultv2-demo -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_DAEMON=ON -DBUILD_CLI=ON -DBUILD_TESTS=ON -DENABLE_WALLET=ON \
  -DBUILD_FLOWMESH2_FOUNDATION_TESTS=ON -DBUILD_FLOWMESH2=ON \
  -DENABLE_REGTEST_SETTLEMENT=ON -DBUILD_GUI=OFF -DENABLE_IPC=OFF -DWITH_CCACHE=OFF &&
cmake --build build-vaultv2-demo --parallel 4 --target b3coind b3coin-cli fm2_daemon fm2_keygen fm2_cli
```

After the build succeeds, run the demo.

```sh
python3 -B test/functional/feature_flowmesh2_native_regtest.py \
  --configfile build-vaultv2-demo/test/config.ini --withdrawals
```

## Check the result

The log shows the deposit waiting for B3 finality and all four B3 nodes accepting
the settlement checkpoints. It should confirm exactly one payout of 25,000,000
atoms (0.025 test B3) to a fresh wallet address. The test rejects an immature
fee input and checks that a second relay with separate inputs is dropped once
the first payout confirms. It verifies the payout again after a restart and a
chain reindex. `Tests successful` marks a completed run and the test removes
its temporary wallets and chain data.

To report your run, share your operating system, the commit printed above, and
the final test output. If the run fails, the output gives the path to
`test_framework.log`. Share the relevant error lines and keep the wallet and seat
key files local.
