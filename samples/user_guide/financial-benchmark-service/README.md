# Financial Benchmark Service

**Apache Axis2/C HTTP/2 JSON Financial Benchmark Service**

## Overview

This service demonstrates Axis2/C performance on **resource-constrained hardware** where Java/WildFly cannot run. It implements real financial calculations used in portfolio management systems.

### The "Single Camera" Use Case

Just as the Kanaha Camera Control system provides value with a single old Android phone, this benchmark service demonstrates that **one modest device** can run production-grade financial calculations.

The Java comparison here is not a straw man — it reflects real enterprise production deployments. Large financial services organizations routinely run **70+ WildFly servers**, all configured at **16 GB RAM minimum**, with the majority at **32 GB or higher**, running portfolio management, securities master, and data processing services under heavy load. These are the real numbers:

| Platform | Edge Device (2 GB) | Enterprise Production Reality |
|----------|--------------------|-----------------------|
| **Java/WildFly 32** | ❌ Cannot start | 16–32+ GB per server (70+ servers) |
| **Node.js/V8** | ⚠️ OOM risk | 4–8 GB |
| **Axis2/C 2.0** | ✅ Runs comfortably | ~30 MB (unchanged at any scale) |

## Operations

### 1. Portfolio Variance (`/portfolioVariance`)

Calculates portfolio variance using covariance matrix multiplication.

**Formula**: σ²_p = Σ_i Σ_j w_i * w_j * σ_ij

**Complexity**: O(n²) - mirrors typical portfolio correlation calculations

| Asset Count | Operations | Target Time |
|-------------|------------|-------------|
| 100 | 10,000 | <1 ms |
| 500 | 250,000 | <10 ms |
| 1,000 | 1,000,000 | <50 ms |
| 2,000 | 4,000,000 | <200 ms |

**Example Request**:
```json
{
    "n_assets": 500,
    "weights": [0.002, 0.002, ...],
    "covariance_matrix": [0.04, 0.006, ...],
    "n_periods_per_year": 1,
    "request_id": "test-001"
}
```

**Example Response**:
```json
{
    "status": "SUCCESS",
    "portfolio_variance": 0.0156,
    "portfolio_volatility": 0.125,
    "annualized_volatility": 0.125,
    "calc_time_us": 4523,
    "matrix_operations": 250000,
    "ops_per_second": 55273894,
    "memory_used_kb": 28456,
    "device_info": "Android Device (Axis2/C 2.0 HTTP/2 JSON)"
}
```

### 2. Monte Carlo Simulation (`/monteCarlo`)

Runs Value at Risk (VaR) simulation using Geometric Brownian Motion.

**Complexity**: n_simulations × n_periods iterations

| Simulations | Periods | Iterations | Target Time |
|-------------|---------|------------|-------------|
| 1,000 | 252 | 252,000 | <10 ms |
| 10,000 | 252 | 2,520,000 | <100 ms |
| 100,000 | 252 | 25,200,000 | <1 s |

**Example Request**:
```json
{
    "n_simulations": 10000,
    "n_periods": 252,
    "initial_value": 1000000,
    "expected_return": 0.08,
    "volatility": 0.20,
    "random_seed": 12345
}
```

**Example Response**:
```json
{
    "status": "SUCCESS",
    "mean_final_value": 1082345.67,
    "var_95": 145678.90,
    "var_99": 234567.89,
    "max_drawdown": 0.234,
    "prob_profit": 0.72,
    "calc_time_us": 234567,
    "simulations_per_second": 42650
}
```

**Correlated book.** Supply `covariance_matrix` (n×n, annualized, as
`composeCovariance` returns it) and `weights` (≥ 0, long-only) and the run
becomes a buy-and-hold multi-asset book: per-step shocks are L·Z with L the
Cholesky factor of Σ, each asset follows its own GBM, and VaR, CVaR, max
drawdown and P(profit) are computed on the book value. `model: "merton"` adds a
systemic jump (one Poisson draw and one log-jump per step for the whole book).
The response adds `simulation_mode: "correlated"`, `n_assets`, the `weights`
used and `portfolio_volatility` = √(w'Σw). A single asset with Σ = [σ²]
reproduces the scalar run bit-for-bit for the same seed. Cost is
n_simulations × n_periods × n_assets asset-steps against the same work
budget (10⁹), so the defaults allow all 100 assets and 100,000 paths allow
about 39; max 100 assets.

```json
{
    "n_simulations": 100000, "n_periods": 252, "initial_value": 1000000,
    "expected_return": 0.08, "random_seed": 12345,
    "weights": [0.2, 0.2, 0.2, 0.2, 0.2],
    "covariance_matrix": [0.072684, 0.062353, ...]
}
```

### 3. Compose Covariance (`/composeCovariance`)

Builds the covariance matrix that `portfolioVariance` consumes from per-asset
volatilities and a correlation structure, and refuses to return one that is not
positive definite.

**Formula**: Σ_ij = vol_i × vol_j × R_ij  (Σ = D·R·D)

`R` is either a full n×n correlation matrix or one uniform correlation `rho`
applied to every pair. The result is checked with a Cholesky decomposition
(O(n³/3)); a matrix that fails returns `FAILED` with the failing index and no
numbers, so nothing non-PSD can reach `portfolioVariance` by this route.

Why it exists: a hypothetical regime ("every vol at 22%, correlation 0.5") has
no covariance matrix to hand, and vols and correlations are short, bounded and
checkable where a raw 25-number matrix is not. The result inherits the vols'
time basis: annualized vols in, annualized Σ out (stamped
`covariance_basis: "annualized"`), which is the basis `portfolioVariance`
assumes by default.

**Example Request** (uniform correlation, the stress case):
```json
{
    "volatilities": [0.243, 0.244, 0.314, 0.219, 0.167],
    "correlation": 0.8,
    "asset_ids": ["MSFT", "AAPL", "AMZN", "JPM", "JNJ"]
}
```

**Example Response**:
```json
{
    "status": "SUCCESS",
    "n_assets": 5,
    "covariance_matrix": [0.059049, 0.047434, 0.061042, 0.042574, 0.032465, ...],
    "correlation_matrix": [1.0, 0.8, 0.8, 0.8, 0.8, 0.8, 1.0, ...],
    "volatilities": [0.243, 0.244, 0.314, 0.219, 0.167],
    "positive_definite": true,
    "positive_definite_checked": true,
    "cholesky_failed_at": -1,
    "min_pivot": 0.00689,
    "calc_time_us": 3,
    "asset_ids": ["MSFT", "AAPL", "AMZN", "JPM", "JNJ"]
}
```

Feeding that `covariance_matrix` to `portfolioVariance` with weights
`[0.25, 0.25, 0.20, 0.15, 0.15]` gives a portfolio
volatility of 0.2228; the same five vols with the historical correlation matrix
give 0.1567. Feeding it to `monteCarlo` with `weights` runs the correlated
book (see operation 2).

**Refusals** name the field: a vol that is not > 0, a `rho` outside [−1, 1], an
asymmetric or non-unit-diagonal `correlation_matrix`, both forms supplied at
once, or a Cholesky failure (`"Not positive definite: Cholesky failed at index
2. With 5 assets a uniform correlation must satisfy -0.25 < rho < 1; got -0.5."`).
`check_positive_definite: false` skips the Cholesky check. The operation is
capped at 500 assets regardless: the check is O(n³), and because the uniform
form builds two n×n matrices from a request of a few dozen bytes, the cap also
bounds how large a reply a tiny request can produce.

### 4. Covariance From Returns (`/covarianceFromReturns`)

Builds the same matrix from data instead of assumptions: the sample covariance
of a return history, annualised, ready for `portfolioVariance` and for the
correlated `monteCarlo`.

**Formula**: Σ_ij = Σ_t (r_it − m_i)(r_jt − m_j) / (M − 1) × `n_periods_per_year`,
over the M observations where every asset is present (Pearson 1896; Bessel's
correction).

Missing data is complete-case: an observation where any asset is `null` is
dropped for every asset, so one common sample backs every entry and the result
is positive semi-definite by construction. `observations_per_pair` reports what
each pair would have had on its own, which is how a caller sees that dropping
was expensive. The same Cholesky check as `composeCovariance` runs on the
result and refuses a rank-deficient sample — fewer complete observations than
assets, or two series that move together exactly.

**Example Request** (two assets, daily returns):
```json
{
    "returns": [[0.0021, -0.0043, 0.0117, null, 0.0005],
                [0.0017, -0.0038, 0.0090, 0.0012, 0.0002]],
    "n_periods_per_year": 252,
    "asset_ids": ["A", "B"]
}
```

**Example Response**:
```json
{
    "status": "SUCCESS",
    "n_assets": 2,
    "n_obs_provided": 5,
    "n_obs_used": 4,
    "n_periods_per_year": 252.0,
    "covariance_matrix": [0.01134336, 0.00903504, 0.00903504, 0.00720447],
    "correlation_matrix": [1.0, 0.9994434, 0.9994434, 1.0],
    "volatilities": [0.1065052, 0.0848791],
    "mean_returns": [0.63, 0.4473],
    "observations_per_pair": [4, 4, 4, 5],
    "positive_definite": true,
    "cholesky_failed_at": -1,
    "calc_time_us": 14
}
```

The `mean_returns` above are annualised from five toy observations, which is
why they read as 63% and 45%: the factor multiplies whatever sample it is
given, and a five-day sample is not a year.

Pass `n_periods_per_year: 1` to keep the input's own basis; pass 12 for
monthly data. The annualised matrix goes to `portfolioVariance` as it is:
that operation takes its matrix as annualised by default (its own
`n_periods_per_year` defaults to 1, and is only for callers holding a
per-period matrix), and it echoes `covariance_basis` so the basis applied is
visible in the response.

**Refusals** name the field: a ragged `returns` row, an element that is neither
a number nor `null`, a non-finite value, fewer than two complete observations,
an asset with zero variance, or a Cholesky failure. Caps are 50 assets and
5,000 observations per asset: unlike the other operations the request itself is
O(n_assets × n_obs) numbers, and a wider book belongs in a file the service
reads rather than in a request body.

**What this is not.** It is the textbook estimator, with no shrinkage and no
pairwise completion. For a history with real gaps, or for a covariance that
feeds an optimiser, a library that has both earns its keep; this operation is
here so that a device holding the returns can produce the matrix without one.

### 5. Scenario Analysis (`/scenarioAnalysis`)

Demonstrates O(1) hash table lookups vs O(n) linear search — a common optimization in enterprise portfolio systems migrating from array scans to hash-based asset lookups.

### 6. Service Metadata (`/metadata`)

Returns service capabilities, device info, and memory usage.

## MCP Tools From an Embedding Application

The MCP stdio transport (`finbench_mcp.c`) exposes this service's operations
as tools. An application that links the transport into a binary of its own can
add tools without editing it, by defining two functions the transport declares
weak:

```c
#include "finbench_mcp.h"

static const finbench_mcp_tool_t my_tools[] = {
    { "covarianceFromCsv", "Read a CSV this device holds ...", "{\"type\":\"object\", ...}" },
    { NULL, NULL, NULL }
};

const finbench_mcp_tool_t *finbench_mcp_extra_tools(void) { return my_tools; }

axis2_char_t *finbench_mcp_extra_dispatch(const axutil_env_t *env,
                                          const axis2_char_t *tool_name,
                                          const axis2_char_t *args_json)
{
    if (strcmp(tool_name, "covarianceFromCsv") != 0) return NULL;  /* not ours */
    return my_csv_covariance(env, args_json);   /* env-allocated; caller frees */
}
```

`tools/list` then reports both catalogs and `tools/call` tries the built-ins
first, so an extra tool cannot shadow one of these operations. The defaults
return NULL, so a plain build of this sample is unchanged. This is the same
weak-symbol arrangement the Android static service registry uses, and it needs
a toolchain that has weak symbols; elsewhere the defaults win and the extra
catalog is simply absent.

Why it exists: this sample has no data of its own. An application that does —
a phone holding a CSV of closes, say — can keep the reading and the path
validation on its side of the line, where the file and its threat model live,
and still reach `covarianceFromReturns` through the same transport.

## Building

### Prerequisites

- Axis2/C 2.0 with HTTP/2 and JSON enabled
- json-c library (libjson-c-dev)
- For Android: NDK r21+ with arm64-v8a support

### Configure and Build

```bash
# From axis2-c root directory
./configure --enable-http2 --enable-json
make
make install
```

### Cross-Compile for Android

```bash
export NDK=/path/to/android-ndk
export TOOLCHAIN=$NDK/toolchains/llvm/prebuilt/linux-x86_64

./configure \
    --host=aarch64-linux-android \
    --enable-http2 \
    --enable-json \
    CC=$TOOLCHAIN/bin/aarch64-linux-android21-clang \
    CXX=$TOOLCHAIN/bin/aarch64-linux-android21-clang++

make
```

## Testing

### Request Validation Tests

`test/test_finbench_validation.c` sends valid and malformed requests to each
operation's `*_json_only` entry point and checks every reply. A malformed
field must come back as `"status": "FAILED"` with an `error_message` naming
it -- a number sent as a string (`"n_assets": "50"`), a value out of range
(a negative `jump_intensity` or `jump_vol`, `generateTestData` with
`n_assets` outside 1-3000), an unknown `model`, jump parameters sent without
`"model": "merton"`, a `request_id` that is not a string, a misplaced
`use_hash_lookup` -- and the valid requests must still succeed, echoing any
`request_id` unchanged. No server is needed; the test links the service
source directly.

With the samples configured with `--enable-json`:

```bash
cd samples/user_guide/financial-benchmark-service
make check
```

Or build and run it on its own against an installed Axis2/C
(`AXIS2C_HOME` pointing at the install):

```bash
gcc -Isrc -I$AXIS2C_HOME/include/axis2-2.0.0 $(pkg-config --cflags json-c) -o test_finbench_validation test/test_finbench_validation.c src/financial_benchmark_service.c -L$AXIS2C_HOME/lib -Wl,-rpath,$AXIS2C_HOME/lib -laxutil $(pkg-config --libs json-c) -lm && ./test_finbench_validation
```

It prints one TAP line per case and exits non-zero if any case fails.

### Fuzzing

`fuzz/fuzz_finbench.c`, at the top of the repository, is a libFuzzer target
that feeds arbitrary bytes to every operation, `generateTestData` included,
and runs the requests that parse through the calculation and serialiser
(the largest are skipped to keep it fast). It has a seed corpus (`fuzz/corpus/finbench/`) and a dictionary of the request
keys (`fuzz/finbench.dict`). `docs/OSS-FUZZ.md` describes how to build and
run it.

### Manual Testing with curl

The service generates its own test portfolios: `generateTestData` returns a
ready-to-use `portfolioVariance` request for `n_assets` equally weighted
assets (1-3000, default 100).

```bash
# 500-asset test portfolio
curl --http2 -k \
    -H "Content-Type: application/json" \
    -d '{"n_assets":500}' \
    -o portfolio_500.json \
    https://192.168.1.100:443/services/FinancialBenchmarkService/generateTestData

# Portfolio variance
curl --http2 -k \
    -H "Content-Type: application/json" \
    -d @portfolio_500.json \
    https://192.168.1.100:443/services/FinancialBenchmarkService/portfolioVariance

# Monte Carlo
curl --http2 -k \
    -H "Content-Type: application/json" \
    -d '{"n_simulations":10000,"n_periods":252,"initial_value":1000000,"expected_return":0.08,"volatility":0.2}' \
    https://192.168.1.100:443/services/FinancialBenchmarkService/monteCarlo

# Metadata
curl --http2 -k \
    https://192.168.1.100:443/services/FinancialBenchmarkService/metadata
```

## Performance Comparison

### The Compelling Demo

On a **$20 used Android phone from 2014** (Galaxy S5, 2GB RAM):

```
┌────────────────────────────────────────────────────────────┐
│  Axis2/C Financial Benchmark                               │
│  ────────────────────────────────────────────────────────  │
│  Device: Samsung Galaxy S5 (2014, 2GB RAM)                 │
│  Test: 500-asset portfolio variance                        │
│  ────────────────────────────────────────────────────────  │
│  Result: 250,000 matrix ops in 4.5ms                       │
│  Memory: 28 MB peak                                        │
│  ────────────────────────────────────────────────────────  │
│  Java/WildFly: Cannot run on this device.                  │
│  Enterprise minimum: 16 GB RAM per WildFly server          │
│  Hardware cost: $20 device vs $5,000–$20,000+ server       │
└────────────────────────────────────────────────────────────┘
```

### Benchmark Results Table

| Test | Axis2/C (2GB device) | Java/WildFly 32 (Enterprise production) |
|------|---------------------|----------------------------------------|
| Portfolio 500 assets | ~5ms | N/A — cannot start on device |
| Monte Carlo 10K sims | ~100ms | N/A — cannot start on device |
| Memory footprint | ~30 MB | 16–32 GB (enterprise: 70+ servers configured this way) |
| Startup time | <1s | 30–60s |
| Hardware cost | $20 used phone | Enterprise server ($5,000–$20,000+) |

## Use Cases

1. **Edge Computing**: Run financial calculations on IoT devices
2. **Mobile Trading**: Portfolio analytics on phones without cloud dependency
3. **Embedded Systems**: Risk calculations on constrained hardware
4. **Cost Reduction**: Replace expensive servers with cheap devices

## License

Apache License 2.0 - See LICENSE file in root directory.
