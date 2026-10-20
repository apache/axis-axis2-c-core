/*
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements. See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef FINANCIAL_BENCHMARK_SERVICE_H
#define FINANCIAL_BENCHMARK_SERVICE_H

/**
 * @file financial_benchmark_service.h
 * @brief Apache Axis2/C HTTP/2 Financial Benchmark Service Header
 *
 * Demonstrates Axis2/C performance on resource-constrained hardware
 * (old Android phones, embedded systems) where Java/WildFly cannot run.
 *
 * Features:
 * - Portfolio variance calculation (O(n²) matrix operations)
 * - Covariance composition Σ = D·R·D with a Cholesky positive-definite check
 * - Monte Carlo simulation (compute-intensive)
 * - Scenario analysis with hash table lookups
 * - Memory-efficient operation for 1-2GB devices
 * - HTTP/2 JSON transport using pure json-c
 *
 * Use Case: "Single Camera" equivalent - one old Android phone running
 * financial calculations that would require expensive server hardware
 * with Java/WildFly stack.
 *
 * @see Java equivalent: https://github.com/apache/axis-axis2-java-core/blob/master/modules/samples/userguide/src/userguide/springbootdemo-tomcat11/src/main/java/userguide/springboot/webservices/FinancialBenchmarkService.java
 */

#include <axutil_env.h>
#include <axutil_hash.h>
#include <json-c/json.h>
#include <time.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* Maximum supported assets for benchmark.
 * Enterprise portfolio management systems commonly have 2000+ assets
 * per department. Cap at 3000 to cover large portfolios with margin.
 * Note: 3000-asset covariance matrix payload is ~135 MB (O(n²)),
 * reachable via MCP stdio but exceeds HTTP 50MB LimitRequestBody. */
#define FINBENCH_MAX_ASSETS         3000
#define FINBENCH_MAX_SCENARIOS      10
#define FINBENCH_MAX_SIMULATIONS    1000000
/* Cap on total Monte Carlo work (n_simulations * n_periods): bounds worst-case
 * CPU so a large n_periods cannot hang a worker thread. */
#define FINBENCH_MAX_WORK           1000000000L
/* Independent cap on Monte Carlo time steps: bounds numerical growth so the
 * simulated value cannot accumulate past DBL_MAX (100000 daily steps ~ 400y). */
#define FINBENCH_MAX_PERIODS        100000

/** Maximum number of percentile levels accepted in a monteCarlo request */
#define FINBENCH_MAX_PERCENTILES    8

/** Maximum assets in a composeCovariance request. Smaller than
 * FINBENCH_MAX_ASSETS for two reasons: the positive-definite check is an
 * O(n³/3) Cholesky, and the uniform-rho form lets a request of a few dozen
 * bytes produce an n² response (two matrices), so the cap also bounds
 * response amplification. 500 assets: ~4e7 Cholesky steps, ~10 MB reply. */
#define FINBENCH_MAX_COV_ASSETS     500

/** Maximum assets in a covarianceFromReturns request. Much smaller than
 * FINBENCH_MAX_COV_ASSETS: the input is O(n_assets x n_obs) numbers rather
 * than a handful, so 50 names x 5000 observations is already 250,000 doubles
 * (~4 MB of JSON), and the estimator itself is O(n_assets^2 x n_obs). A book
 * wider than this belongs in a file the service reads, not in a request. */
#define FINBENCH_MAX_RET_ASSETS     50

/** Maximum observations per asset in a covarianceFromReturns request.
 * 5,000 daily returns is about twenty years. */
#define FINBENCH_MAX_OBS            5000

/** Default periodisation for covarianceFromReturns: US equity trading days.
 * Daily variance scales linearly with the horizon under i.i.d. returns, so
 * the annual covariance is the per-period covariance times this factor. */
#define FINBENCH_DEFAULT_PERIODS_PER_YEAR   252.0

/** Maximum assets in a correlated (multi-asset) monteCarlo request. The work
 * cap for a book is n_simulations × n_periods × n_assets ≤ FINBENCH_MAX_WORK:
 * one asset-step (a normal draw and an exp()) is the unit, so the defaults
 * (10,000 × 252) allow all 100 assets and 100,000 paths allow about 39. The
 * O(n_assets²) Cholesky product is cheap next to the transcendentals and is
 * bounded by this cap, adding at most a few multiples of wall time at n=100. */
#define FINBENCH_MAX_MC_ASSETS      100

/** Terminal value assigned to a path whose GBM step overflowed (see the
 * numerical-edge-cases note). Chosen so that it survives everything the
 * statistics do to it: squared it is 1e300, and a million of them summed
 * (or a million squares summed) stay below DBL_MAX, so no +Inf or NaN can
 * enter the mean, the variance or the sort. 1e308 was used before and did
 * overflow when squared. */
#define FINBENCH_EXTREME_VALUE      1e150

/** Monte Carlo model selection constants */
#define FINBENCH_MODEL_GBM          0   /* Geometric Brownian Motion (default) */
#define FINBENCH_MODEL_MERTON       1   /* Merton (1976) jump-diffusion */

/* Memory constraint for Android devices */
#define FINBENCH_MEMORY_CONSTRAINT_MB   512

/* Status constants */
#define FINBENCH_STATUS_SUCCESS     "SUCCESS"
#define FINBENCH_STATUS_FAILED      "FAILED"

/** Size of the input_error buffer each request struct carries. */
#define FINBENCH_INPUT_ERROR_LEN    256

/* ============================================================================
 * Portfolio Variance Calculation
 *
 * Calculates portfolio variance using covariance matrix multiplication.
 * This is an O(n²) operation that mirrors common correlation calculations.
 *
 * Formula: σ²_p = Σ_i Σ_j w_i * w_j * σ_ij
 *   where w = weights vector, σ = covariance matrix
 *
 * Intuition for readers new to portfolio math:
 *   A portfolio of N assets has N individual volatilities (how much each
 *   asset moves) AND N×N pairwise correlations (how they move together).
 *   The covariance matrix packages both facts in one 2D structure:
 *       cov[i][j] = vol_i * vol_j * corr_ij
 *   so the diagonal is each asset's variance (vol² — NOT vol) and the
 *   off-diagonal is the co-movement between pairs. A single portfolio
 *   number σ_p collapses all that into one risk figure by weighting each
 *   pairwise term by the caller's asset weights and summing. Lower
 *   (or negative) off-diagonals give diversification benefit: σ_p can be
 *   meaningfully smaller than the weighted-average of individual vols.
 *
 * Time basis (important — frequency consistency):
 *   σ²_p is computed in whatever time basis the input covariance matrix
 *   uses. The matrix is taken as ANNUALIZED by default
 *   (n_periods_per_year = 1), which is the basis composeCovariance and
 *   covarianceFromReturns emit and every documented example uses; then
 *   annualized_volatility equals portfolio_volatility. A caller with a
 *   PER-PERIOD matrix (daily, weekly, monthly) passes n_periods_per_year
 *   = 252, 52 or 12, and annualized_volatility is sqrt(σ²_p) times
 *   sqrt(n_periods_per_year). The response echoes n_periods_per_year and
 *   covariance_basis ("annualized" | "per_period") so the basis applied is
 *   visible. (Until 2026-09 the default was 252, which on an annualized
 *   matrix over-reported by sqrt(252) ~ 15.9 with nothing to flag it.)
 *   The service cannot detect the mismatch itself: a daily
 *   and an annualized covariance matrix are both valid PSD matrices,
 *   and only the caller knows which was supplied.
 *
 * Numerical edge case — non-PSD input:
 *   A mathematically valid covariance matrix is positive-semi-definite
 *   (PSD). A matrix that is not PSD (from mixed-frequency estimation,
 *   shrinkage gone too far, or bad copy-paste) can yield negative
 *   σ²_p from the w'Σw accumulator. The implementation clamps such
 *   tiny negatives to zero before sqrt to avoid NaN, but callers
 *   who want hard rejection should validate PSD upstream.
 * ============================================================================
 */

/**
 * @brief Portfolio Variance Request
 */
typedef struct finbench_portfolio_variance_request
{
    /** Number of assets in portfolio (must be in [1, FINBENCH_MAX_ASSETS]). */
    int n_assets;

    /**
     * Portfolio weights (array of exactly n_assets). Must sum to 1.0 within
     * 1e-4 unless normalize_weights=true, in which case the service
     * rescales them in place. Fractional / short positions (negative
     * weights) are allowed; the math is identical for long-short books.
     */
    double *weights;

    /**
     * Covariance matrix, flattened row-major: element (i,j) is at index
     * i * n_assets + j. Its time basis must match n_periods_per_year: an
     * annualized matrix (the default, n_periods_per_year = 1; what
     * composeCovariance and covarianceFromReturns return), or a per-period
     * matrix with n_periods_per_year = 252 (daily), 52 (weekly), 12 (monthly).
     * A real covariance matrix is symmetric and positive-semi-definite.
     * Symmetry is enforced (within FINBENCH_CORR_TOL, as monteCarlo and
     * composeCovariance enforce it) and an asymmetric matrix is refused
     * naming the index. Positive semi-definiteness is not checked in full
     * (that is what composeCovariance and covarianceFromReturns do when
     * they build a matrix), but a w'Σw that comes out negative beyond
     * rounding scale is refused rather than clamped to a zero volatility.
     */
    double *covariance_matrix;

    /** Optional: Asset identifiers for reporting */
    char **asset_ids;

    /** Request identifier for tracing */
    char *request_id;

    /** Actual array lengths as parsed (for dimension validation before computation) */
    int weights_provided;         /* length of weights[] in JSON */
    int matrix_elements_provided; /* length of covariance_matrix[] in JSON (flat count) */

    /**
     * Normalize weights to sum to 1.0 before computing variance.
     * When AXIS2_TRUE, weights are rescaled in-place if their sum != 1.0.
     * When AXIS2_FALSE (default), weights that do not sum to 1.0 return an error.
     * Quants often work with unnormalized exposures; this avoids a pre-processing step.
     */
    axis2_bool_t normalize_weights;

    /**
     * Periods per year of the INPUT matrix, used to annualize volatility.
     * Default: 1 — the matrix is already annualized (the basis the service's
     * own producers emit). Pass 252 for a daily matrix (260 for some
     * fixed-income conventions, 365 for crypto), 52 weekly, 12 monthly.
     */
    int n_periods_per_year;

    /**
     * Set by the parser when the request says covariance_basis "annualized"
     * but also carries n_periods_per_year other than 1 — the shape of a
     * covarianceFromReturns response passed straight back in, whose
     * n_periods_per_year is the factor already applied. Refused rather than
     * guessed: honouring either field silently could be the wrong one.
     */
    axis2_bool_t basis_conflict;

    /** n_periods_per_year was present but not a positive whole number; refused. */
    axis2_bool_t n_periods_per_year_invalid;

    /**
     * First refused optional field, as the error_message to return; empty
     * when the request parsed cleanly. A field present with the wrong type
     * or an out-of-range value is refused rather than defaulted.
     */
    char input_error[FINBENCH_INPUT_ERROR_LEN];

} finbench_portfolio_variance_request_t;

/**
 * @brief Portfolio Variance Response
 */
typedef struct finbench_portfolio_variance_response
{
    /** Processing status */
    char *status;

    /** Portfolio variance (σ²) */
    double portfolio_variance;

    /** Portfolio volatility (σ = sqrt(variance)) */
    double portfolio_volatility;

    /** Annualized volatility (σ × sqrt(n_periods_per_year)) */
    double annualized_volatility;

    /** The n_periods_per_year that was applied (echoed; 1 = matrix taken as
     * annualized). 0 on a failed response. Serialized with covariance_basis. */
    int n_periods_per_year;

    /** Actual sum of weights as provided (before any normalization) */
    double weight_sum;

    /** Whether weights were renormalized to 1.0 (only when normalize_weights=true) */
    axis2_bool_t weights_normalized;

    /** Processing time in microseconds */
    long calc_time_us;

    /** Peak memory used in KB */
    int memory_used_kb;

    /** Number of matrix operations performed */
    long matrix_operations;

    /** Throughput: operations per second */
    double ops_per_second;

    /** Error message (if status == FAILED) */
    char *error_message;

    /** Request ID echo */
    char *request_id;

    /** Device info for demo purposes */
    char *device_info;

} finbench_portfolio_variance_response_t;

/* ============================================================================
 * Compose Covariance
 *
 * Builds a covariance matrix from per-asset volatilities and a correlation
 * structure, and checks that the result is positive definite before anyone
 * feeds it to portfolioVariance. This is the Σ = D·R·D decomposition:
 *
 *   Σ_ij = vol_i · vol_j · R_ij
 *
 * where D = diag(vol) and R is the correlation matrix. R is either supplied
 * in full (n×n, flat row-major or 2D) or as a single uniform off-diagonal
 * value ρ (R_ii = 1, R_ij = ρ for i≠j) — the "all correlations go to 0.8"
 * stress case.
 *
 * Why this exists:
 *   A caller who wants a hypothetical regime — "every vol at 22%, correlation
 *   0.5" — has no covariance matrix to hand and should not type one. Vols and
 *   correlations are short, human-readable, and bounded ([−1, 1] for ρ,
 *   > 0 for vol), so they can be validated. A 5×5 covariance matrix is 25
 *   unlabeled numbers that cannot. This operation is the validated front
 *   door; portfolioVariance stays the raw one.
 *
 * Positive definiteness:
 *   portfolioVariance documents that it does not check PSD and that a bad
 *   matrix yields a clamped-to-zero variance with no error. This operation
 *   closes that gap for matrices it produces: it runs a Cholesky
 *   decomposition (Σ = L·Lᵀ) and reports FAILED with the failing pivot
 *   index if any pivot is ≤ 0. Cholesky is O(n³/3), so on constrained
 *   hardware a 3000-asset check costs seconds; check_positive_definite=false
 *   skips it. For the uniform-ρ form the condition is closed-form:
 *   Σ is positive definite iff −1/(n−1) < ρ < 1 (with all vols > 0), and the
 *   Cholesky result agrees with that.
 *
 * Time basis:
 *   Σ inherits the basis of the vols. Annualized vols in → annualized Σ out,
 *   which is the usual case; pass that Σ to portfolioVariance with
 *   n_periods_per_year=1. The service does not annualize or de-annualize.
 * ============================================================================
 */

/** Tolerance for correlation-matrix symmetry and unit-diagonal checks. */
#define FINBENCH_CORR_TOL           1e-6

/**
 * @brief Compose Covariance Request
 */
typedef struct finbench_compose_covariance_request
{
    /** Number of assets (must be in [1, FINBENCH_MAX_COV_ASSETS]); inferred from volatilities if absent. */
    int n_assets;

    /** Per-asset volatilities (exactly n_assets, each finite and > 0). Basis is the caller's. */
    double *volatilities;

    /** Length of volatilities[] as parsed, for dimension validation. */
    int volatilities_provided;

    /**
     * Uniform off-diagonal correlation ρ, used when correlation_matrix is
     * absent. Must be in [−1, 1]. has_correlation records whether the field
     * was present at all.
     */
    double correlation;
    axis2_bool_t has_correlation;

    /**
     * Full correlation matrix, flattened row-major (element (i,j) at
     * i*n_assets + j), or NULL when the uniform form is used. Accepts the
     * same flat or 2D JSON shapes as portfolioVariance's covariance_matrix.
     * Must be symmetric within FINBENCH_CORR_TOL, have a unit diagonal
     * within FINBENCH_CORR_TOL, and every entry in [−1, 1].
     */
    double *correlation_matrix;

    /** Flat element count of correlation_matrix as parsed; -1 for a ragged 2D shape. */
    int matrix_elements_provided;

    /** Run the Cholesky positive-definiteness check (default true). */
    axis2_bool_t check_positive_definite;

    /** Optional asset identifiers, echoed in the response (exactly n_assets if present). */
    char **asset_ids;

    /** Request identifier for tracing */
    char *request_id;

    /**
     * First refused optional field, as the error_message to return; empty
     * when the request parsed cleanly. A field present with the wrong type
     * or an out-of-range value is refused rather than defaulted.
     */
    char input_error[FINBENCH_INPUT_ERROR_LEN];

} finbench_compose_covariance_request_t;

/**
 * @brief Compose Covariance Response
 */
typedef struct finbench_compose_covariance_response
{
    /** Processing status */
    char *status;

    /** Number of assets */
    int n_assets;

    /** Σ, flattened row-major, n_assets² elements. NULL on FAILED. */
    double *covariance_matrix;

    /** R as used (uniform ρ expanded, or the caller's), flattened row-major. NULL on FAILED. */
    double *correlation_matrix;

    /** Volatilities as supplied. NULL on FAILED. */
    double *volatilities;

    /** Whether Cholesky succeeded. AXIS2_FALSE also when the check was skipped. */
    axis2_bool_t positive_definite;

    /** Whether the Cholesky check ran at all (check_positive_definite). */
    axis2_bool_t positive_definite_checked;

    /** Index of the first non-positive Cholesky pivot, or -1. */
    int cholesky_failed_at;

    /** Smallest Cholesky pivot L_ii² seen (a conditioning diagnostic); 0 if not checked. */
    double min_pivot;

    /** Processing time in microseconds */
    long calc_time_us;

    /** Peak memory used in KB */
    int memory_used_kb;

    /** Error message (if status == FAILED) */
    char *error_message;

    /** Asset identifiers echo (may be NULL) */
    char **asset_ids;

    /** Request ID echo */
    char *request_id;

    /** Device info for demo purposes */
    char *device_info;

} finbench_compose_covariance_response_t;

/**
 * @brief Covariance From Returns Request
 *
 * Sample covariance of a return matrix: the estimator the JavaScript in the
 * demo app runs on its CSV, moved into C so the same numbers can be produced
 * without a browser. Pearson (1896); Bessel's (n-1) correction.
 *
 * Missing data is complete-case: an observation where any asset is missing is
 * dropped for every asset, so the matrix comes from one common sample and is
 * positive semi-definite by construction. observations_per_pair in the
 * response reports what a pairwise-complete estimator would have had to work
 * with, so a caller can see when dropping was expensive. A production
 * estimator would add pairwise completion and shrinkage; this one does not.
 */
typedef struct finbench_covariance_from_returns_request
{
    /** Number of assets (rows); inferred from a 2D returns array. */
    int n_assets;

    /** Number of observations per asset (columns); inferred from the first row. */
    int n_obs;

    /**
     * Returns, row-major: asset i observation t at i*n_obs + t. A JSON null
     * is stored as NaN and means "not observed"; every other element must be
     * a number. Periodic returns (log or simple, the caller's choice), not
     * prices and not percentages.
     */
    double *returns;

    /** Outer array length as parsed, for dimension validation. */
    int rows_provided;

    /** Row length used (first row, or the flat element count). */
    int obs_provided;

    /** First row whose length differs from the first row's, else -1. */
    int ragged_at;

    /** Position of the first element that is neither a number nor null, else -1. */
    int bad_value_row;
    int bad_value_col;

    /** AXIS2_TRUE when returns arrived flat (n_assets*n_obs) rather than 2D. */
    axis2_bool_t flat_shape;

    /**
     * Periods per year used to annualise: the covariance is multiplied by it
     * and the mean returns with it. Must be finite and > 0. Pass 1 to leave
     * the result in the input's own basis. Default
     * FINBENCH_DEFAULT_PERIODS_PER_YEAR.
     */
    double n_periods_per_year;
    /** n_periods_per_year was present but not a positive number; refused. */
    axis2_bool_t n_periods_per_year_invalid;

    /** Run the Cholesky positive-definiteness check (default true). */
    axis2_bool_t check_positive_definite;

    /** Optional asset identifiers, echoed in the response (exactly n_assets if present). */
    char **asset_ids;

    /** Request identifier for tracing */
    char *request_id;

    /**
     * First refused optional field, as the error_message to return; empty
     * when the request parsed cleanly. A field present with the wrong type
     * or an out-of-range value is refused rather than defaulted.
     */
    char input_error[FINBENCH_INPUT_ERROR_LEN];

} finbench_covariance_from_returns_request_t;

/**
 * @brief Covariance From Returns Response
 */
typedef struct finbench_covariance_from_returns_response
{
    /** Processing status */
    char *status;

    /** Number of assets */
    int n_assets;

    /** Observations supplied per asset */
    int n_obs_provided;

    /** Complete observations the estimator actually used */
    int n_obs_used;

    /** Annualisation factor as applied */
    double n_periods_per_year;

    /** Sigma, flattened row-major, n_assets^2 elements. NULL on FAILED. */
    double *covariance_matrix;

    /** Correlation matrix implied by Sigma, flattened row-major. NULL on FAILED. */
    double *correlation_matrix;

    /** Per-asset volatilities, sqrt of the diagonal. NULL on FAILED. */
    double *volatilities;

    /** Per-asset mean return, annualised with the same factor. NULL on FAILED. */
    double *mean_returns;

    /**
     * Observations where both assets of the pair are present, flattened
     * row-major. Equal to n_obs_used everywhere when nothing is missing; a
     * pair above it lost data to another asset's gaps. NULL on FAILED.
     */
    int *observations_per_pair;

    /** Whether Cholesky succeeded. AXIS2_FALSE also when the check was skipped. */
    axis2_bool_t positive_definite;

    /** Whether the Cholesky check ran at all (check_positive_definite). */
    axis2_bool_t positive_definite_checked;

    /** Index of the first non-positive Cholesky pivot, or -1. */
    int cholesky_failed_at;

    /** Smallest Cholesky pivot L_ii^2 seen (a conditioning diagnostic); 0 if not checked. */
    double min_pivot;

    /** Processing time in microseconds */
    long calc_time_us;

    /** Peak memory used in KB */
    int memory_used_kb;

    /** Error message (if status == FAILED) */
    char *error_message;

    /** Asset identifiers echo (may be NULL) */
    char **asset_ids;

    /** Request ID echo */
    char *request_id;

    /** Device info for demo purposes */
    char *device_info;

} finbench_covariance_from_returns_response_t;

/* ============================================================================
 * Monte Carlo Simulation
 *
 * Compute-intensive simulation for Value at Risk (VaR) calculations.
 * Demonstrates raw compute performance advantage of C over JVM.
 *
 * Models:
 *
 * GBM (model=0, default): Geometric Brownian Motion, the standard textbook
 * process for equity prices. Each period:
 *   S(t+dt) = S(t) * exp((μ − σ²/2) * dt  +  σ * sqrt(dt) * Z)
 *   where Z ~ N(0,1), μ = expected_return, σ = volatility, dt = 1/n_periods_per_year.
 *
 * Merton jump-diffusion (model=1): GBM plus a compound Poisson jump
 * process that captures the fat tails and discontinuities (crashes, gaps)
 * that GBM misses. Each period:
 *   S(t+dt) = S(t) * exp((μ − σ²/2 − λk)*dt + σ√dt*Z) * J
 *   where J = exp(μ_J + σ_J * W) with probability λ*dt, else J = 1.
 *   Z,W ~ N(0,1) independent. k = exp(μ_J + σ_J²/2) − 1 is the
 *   expected percentage jump, subtracted from drift to preserve
 *   E[S(T)] = S(0)*exp(μ*T).
 * Reference: Merton, R. (1976). "Option pricing when underlying stock
 * returns are discontinuous." J. Financial Economics, 3(1-2): 125-144.
 *
 * Intuition for readers new to GBM:
 *   GBM produces log-normal terminal prices: S(T)/S(0) is log-normal, so
 *   S(T) is always > 0 (prices cannot go negative). The exp(...) is the
 *   multiplicative return over one time step, and compounding one step
 *   to the next gives the full path. The {@code −σ²/2} correction
 *   (Itô's lemma) ensures E[S(T)] = S(0) * exp(μ * T); WITHOUT it, the
 *   expected terminal value would drift upward with higher volatility.
 *   This correction is the single most common bug in home-grown GBM
 *   code and is implemented here verbatim.
 *
 * Correlated multi-asset book (covariance_matrix + weights present):
 *   The book is simulated buy-and-hold: each asset starts at w_i·S(0) and
 *   follows its own GBM, with the n shocks per step drawn as ε = L·Z where
 *   L·Lᵀ = Σ (Cholesky) and Z ~ N(0,1)ⁿ. Per asset and step:
 *     S_i(t+dt) = S_i(t) · exp((μ_i − Σ_ii/2 − λk)·dt + √dt·(L·Z)_i) · J
 *   and the book value is V(t) = Σ_i S_i(t); VaR, CVaR, drawdown and
 *   P(profit) are computed on V exactly as in the single-asset case.
 *   Buy-and-hold means weights drift with prices (no rebalancing), which is
 *   the right model for a static book over a VaR horizon; a constantly
 *   rebalanced book would be a different, slightly lower-variance process.
 *   Under Merton the jump is systemic: one Poisson draw per step and one
 *   log-jump magnitude applied to every asset, which is the crash case the
 *   model exists for. Independent per-asset jumps are not offered.
 *   With one asset and Σ = [σ²] this reduces to the scalar path above and
 *   consumes the PRNG in the same order, so a single-asset correlated run
 *   reproduces the scalar run bit-for-bit for the same seed (provided
 *   sqrt(Σ₁₁) == σ exactly, e.g. σ = 0.25).
 *   Work cap: n_simulations × n_periods × n_assets ≤ FINBENCH_MAX_WORK
 *   (asset-steps), plus n_assets ≤ FINBENCH_MAX_MC_ASSETS.
 *
 * VaR sign convention: var_95, var_99, and cvar_95 are returned as
 *   POSITIVE LOSS MAGNITUDES in base-currency units. So var_95 = 252000
 *   means "there is a 5% chance of losing $252k or more over the
 *   simulated horizon". A negative VaR is meaningful and indicates a
 *   profit at that percentile (the tail outcome is still a gain); a
 *   zero VaR means break-even at that percentile.
 *
 * Estimator detail (floor(p * N) percentile rule):
 *   After sorting ascending, VaR at level p is computed as
 *       var_p = initial_value - sorted_final_values[floor(p * n_sims)]
 *   and CVaR at 95% is the average of the floor(0.05 * n_sims) worst
 *   outcomes (positions 0..idx_5-1 after sort). This matches the textbook
 *   E[L | L ≥ VaR_95] to within one observation for large n_sims; systems
 *   that reconcile against NumPy / R should be aware that alternate
 *   estimators (e.g., ceil((1-p)*N)-1, or interpolation between ranks)
 *   can give minutely different numbers.
 *
 * Reproducibility (PRNG scope):
 *   When random_seed != 0, the xorshift128plus PRNG is seeded
 *   deterministically, so repeated runs with the same seed yield
 *   bit-identical output AGAINST THIS IMPLEMENTATION. Reproducibility
 *   is per-PRNG, NOT cross-PRNG: the same seed under java.util.Random
 *   (LCG), NumPy's Generator (PCG64), or Mersenne Twister produces
 *   DIFFERENT numbers. Cross-system comparison must use the same PRNG
 *   or compare distributions rather than bit-exact outputs.
 *
 * Numerical edge cases:
 *   - exp() overflow: extreme volatility × long horizon can push the
 *     GBM exponent past ~709 (log DBL_MAX). A step whose exponent exceeds
 *     709, or whose product is no longer finite, ends the path: it is
 *     recorded as a terminal extreme outcome (FINBENCH_EXTREME_VALUE,
 *     1e150) and simulated no further, so +Inf never reaches the sort or
 *     the sums — the sentinel is sized so that squaring it and summing a
 *     million of them both stay finite. Capping the
 *     exponent and continuing would only defer the overflow to the next
 *     step. NOTE: this diverges from Axis2/Java, which deliberately does
 *     NOT guard — Java prefers NaN propagation as an alarm. Both choices
 *     are defensible for their respective ecosystems.
 *   - Variance: computed with a two-pass estimator (mean first, then the
 *     sum of squared deviations), which cannot go negative, so no clamp
 *     is needed before the final sqrt. The one-pass sumSq/N − mean² form
 *     was replaced for exactly that cancellation problem.
 * ============================================================================
 */

/**
 * @brief Monte Carlo Simulation Request
 */
typedef struct finbench_monte_carlo_request
{
    /**
     * Number of simulation paths. More paths → smoother VaR / CVaR
     * estimates but linear additional work. Must be in [1, FINBENCH_MAX_SIMULATIONS].
     * Default when absent from JSON: 10000.
     */
    int n_simulations;

    /**
     * Number of time steps per simulated path. The simulated horizon in
     * years is n_periods / n_periods_per_year. A 1-day VaR uses n_periods=1
     * with n_periods_per_year=252; a 10-day regulatory VaR uses n_periods=10.
     * Default: 252 (one trading year at daily granularity).
     */
    int n_periods;

    /**
     * Starting portfolio value. Must be > 0 — GBM evolves multiplicatively
     * through exp(...) and is undefined for non-positive starting values.
     * The service rejects initial_value <= 0 fail-fast.
     * Default: 1,000,000.0.
     */
    double initial_value;

    /**
     * ANNUALIZED expected return as a decimal. 0.08 means 8% per year
     * (NOT 8.0). This is the μ parameter of the GBM log-return process
     * on an annual basis; the service de-annualizes to per-step drift
     * via dt = 1 / n_periods_per_year. Default: 0.08.
     */
    double expected_return;

    /**
     * ANNUALIZED volatility as a decimal. 0.20 means 20% annualized std
     * dev (NOT 20.0). Must be >= 0 (the service rejects negative values).
     * For extreme values (σ > 1.0 i.e. > 100%) combined with long horizons,
     * the exp(...) term in the GBM inner loop can overflow to +Inf; such a
     * path is ended as a terminal extreme outcome so one blown path does
     * not corrupt the entire response. Default: 0.20.
     */
    double volatility;

    /**
     * PRNG seed. 0 (default) → seeded from time(NULL), producing
     * non-deterministic runs. A non-zero value seeds the xorshift128plus
     * state deterministically so repeated runs with the same seed
     * produce bit-identical output under THIS implementation. Cross-PRNG
     * reproducibility does not hold — see the Monte Carlo section header
     * for details.
     */
    uint32_t random_seed;

    /**
     * Number of time steps per year used to de-annualize μ and σ for the
     * simulation step dt = 1 / n_periods_per_year. This picks the
     * discretization GRANULARITY — it does not change the input frequency
     * (expected_return and volatility are ALWAYS annualized, see above).
     * For equity daily simulation: 252 (US trading days) or 260
     * (calendar-day-ish). For weekly: 52. For monthly: 12. Default: 252.
     * Mismatching the granularity with n_periods (e.g., n_periods_per_year=1
     * with n_periods=252 to simulate "a year") silently produces a
     * mathematically different VaR — the horizon becomes 252 years of
     * annual steps rather than one year of daily steps.
     */
    int n_periods_per_year;
    /** n_periods_per_year was present but not a positive whole number; refused. */
    axis2_bool_t n_periods_per_year_invalid;

    /**
     * Percentile levels for VaR reporting, values strictly in (0, 1). The
     * service interprets p as a LOSS PROBABILITY, so 0.05 means "5% chance
     * of losing at least VaR_p" (i.e., a 95% VaR). Defaults: {0.01, 0.05}.
     * Up to FINBENCH_MAX_PERCENTILES values; the parser refuses more, and
     * refuses a value that is not a number strictly inside (0, 1).
     *
     * Estimator: floor(p * n_sims). After ascending sort,
     *   VaR_p = initial_value - sorted_final_values[floor(p * n_sims)]
     * so p = 0.01 gives the 1st-percentile WORST outcome. Callers
     * reconciling against other risk systems should note that
     * interpolation-based estimators and ceil((1-p)*N)-1 can differ by
     * one observation; the difference shrinks as n_sims grows.
     */
    double percentiles[FINBENCH_MAX_PERCENTILES];

    /** Number of entries in percentiles[]. 0 → use defaults {0.01, 0.05}. */
    int n_percentiles;

    /**
     * Simulation model selection. Determines the stochastic process used
     * to evolve prices at each time step.
     *
     *   0 = FINBENCH_MODEL_GBM (default): Geometric Brownian Motion.
     *       Constant volatility, continuous paths (no jumps). The textbook
     *       baseline — same process underlying Black-Scholes. Appropriate
     *       when the caller wants a clean, analytically-tractable model
     *       that matches every quant's intuition. Understates tail risk
     *       because real return distributions exhibit excess kurtosis
     *       (fat tails) and occasional discontinuities (gaps, flash crashes).
     *
     *   1 = FINBENCH_MODEL_MERTON: Merton (1976) jump-diffusion.
     *       GBM plus a compound Poisson jump process:
     *         S(t+dt) = S(t) * exp(drift_adj*dt + σ√dt*Z) * J
     *       where J = exp(jump_mean + jump_vol * W) with probability λ*dt
     *       per step, J = 1 otherwise. Z,W ~ N(0,1) independent.
     *
     *       The drift correction becomes (μ − σ²/2 − λ*k)*dt where
     *       k = exp(jump_mean + jump_vol²/2) − 1 is the expected
     *       percentage jump size. This ensures E[S(T)] = S(0)*exp(μ*T)
     *       regardless of jump parameters — the same Itô-compensation
     *       principle as GBM, extended to jumps.
     *
     *       Merton (1976). "Option pricing when underlying stock returns
     *       are discontinuous." Journal of Financial Economics, 3(1-2):
     *       125-144.
     *
     *       Calibration guidance:
     *         jump_intensity = 1.0-3.0 (jumps per year; S&P 500 ≈ 1-2)
     *         jump_mean = -0.02 to -0.05 (jumps are typically negative)
     *         jump_vol  = 0.03 to 0.10 (jump size uncertainty)
     *       These defaults produce 1-3 jumps per simulated year, each
     *       averaging a few percent down with some variance — matching
     *       the empirical observation that equity markets crash more
     *       often and harder than GBM predicts.
     */
    int model;

    /**
     * Jump-diffusion parameters (Merton model only). The JSON parser
     * refuses them when model is not "merton"; a direct C caller's values
     * are range-checked either way and used only by the Merton simulator.
     *
     * jump_intensity: Expected number of jumps per YEAR (Poisson λ).
     *   Must be >= 0. Default: 1.0. At λ=1, the expected number of jumps
     *   per 252-day simulation is 1.0; the actual count follows Poisson(1).
     *   Higher values increase kurtosis of the return distribution.
     *
     * jump_mean: Mean of the log-normal jump size distribution.
     *   Negative values produce downward jumps on average (crashes).
     *   Default: -0.03 (average jump = ~3% drop). A value of 0.0 means
     *   jumps are symmetric around no-change.
     *
     * jump_vol: Volatility (std dev) of the log-normal jump size.
     *   Controls how variable individual jump magnitudes are.
     *   Default: 0.05. Must be >= 0. At jump_vol=0, every jump has
     *   exactly the same size (exp(jump_mean)).
     */
    double jump_intensity;
    double jump_mean;
    double jump_vol;

    /* ---- Correlated multi-asset book (present when covariance_matrix is given) ---- */

    /**
     * Number of assets in the book, 0 for the single-asset simulation.
     * Inferred from the weights array when absent. Max FINBENCH_MAX_MC_ASSETS.
     */
    int n_assets;

    /**
     * Portfolio weights (exactly n_assets, each >= 0). Long-only: a buy-and-hold
     * short position needs margin and financing assumptions this simulator
     * does not model, so negative weights are refused rather than mis-simulated.
     * Must sum to 1.0 within 1e-4 unless normalize_weights is set.
     */
    double *weights;
    int weights_provided;
    axis2_bool_t normalize_weights;

    /**
     * Covariance matrix Σ, flattened row-major (n_assets × n_assets), on the
     * same annualized basis as `volatility` — the per-step covariance is Σ·dt
     * with dt = 1/n_periods_per_year. composeCovariance produces exactly this
     * from vols and correlations. Must be symmetric positive definite: the
     * simulator takes its Cholesky factor L and refuses a matrix that has none.
     */
    double *covariance_matrix;
    int matrix_elements_provided;   /* flat count as parsed; -1 for a ragged 2D shape */
    /** covariance_matrix was present but not a JSON array; the run is refused. */
    axis2_bool_t covariance_matrix_malformed;

    /**
     * Per-asset annualized drifts (exactly n_assets). Optional: when absent,
     * every asset uses the scalar expected_return.
     */
    double *expected_returns;
    int expected_returns_provided;

    /** Request identifier */
    char *request_id;

    /**
     * First refused optional field, as the error_message to return; empty
     * when the request parsed cleanly. A field present with the wrong type
     * or an out-of-range value is refused rather than defaulted.
     */
    char input_error[FINBENCH_INPUT_ERROR_LEN];

} finbench_monte_carlo_request_t;

/**
 * @brief Monte Carlo Simulation Response
 */
typedef struct finbench_monte_carlo_response
{
    /** Processing status */
    char *status;

    /** Mean final portfolio value */
    double mean_final_value;

    /** Median final portfolio value */
    double median_final_value;

    /** Standard deviation of final values */
    double std_dev_final_value;

    /** Value at Risk 95% (5th percentile loss) — always populated */
    double var_95;

    /** Value at Risk 99% (1st percentile loss) — always populated */
    double var_99;

    /** Conditional VaR 95% (Expected Shortfall) — always populated */
    double cvar_95;

    /**
     * Per-request percentile VaR values (parallel to request->percentiles[]).
     * var_at_percentile[i] = initial_value - sorted_final_values[percentiles[i] * n_sims]
     * Count is stored in n_percentiles; up to 8 entries.
     */
    double var_at_percentile[FINBENCH_MAX_PERCENTILES];
    double percentile_levels[FINBENCH_MAX_PERCENTILES];
    int n_percentiles;

    /** Maximum drawdown observed */
    double max_drawdown;

    /** Probability of profit */
    double prob_profit;

    /** Processing time in microseconds */
    long calc_time_us;

    /** Simulations per second achieved */
    double simulations_per_second;

    /** Memory used in KB */
    int memory_used_kb;

    /** Model used for this simulation: "gbm" or "merton" */
    char *model;

    /** "single" (scalar vol) or "correlated" (Σ + weights through a Cholesky factor) */
    char *simulation_mode;

    /** Correlated mode only: number of assets, else 0 */
    int n_assets;

    /** Correlated mode only: the weights actually used (after normalization) */
    double *weights;

    /** Correlated mode only: sqrt(w'Σw) on the input basis — the book volatility
     * a scalar run of the same book would need, and the number portfolioVariance
     * returns for the same inputs. */
    double portfolio_volatility;

    /** Error message (if any) */
    char *error_message;

    /** Request ID echo */
    char *request_id;

} finbench_monte_carlo_response_t;

/* ============================================================================
 * Scenario Analysis (mirrors common financial patterns)
 *
 * Demonstrates O(1) hash table lookups vs O(n) array scans.
 *
 * Financial computation per asset:
 *   expected_return_i = Σ_k  p_k * (scenario_price_k / current_price - 1)
 *   upside_i          = Σ_k  p_k * max(0, scenario_price_k - current_price) * position_size
 *   downside_i        = Σ_k  p_k * max(0, current_price - scenario_price_k) * position_size
 *   weighted_value_i  = Σ_k  p_k * scenario_price_k * position_size
 *
 * Intuition for readers new to scenario analysis:
 *   Unlike Monte Carlo (which SAMPLES from a continuous distribution),
 *   scenario analysis sums over a FEW discrete user-defined outcomes
 *   (e.g., "bull", "base", "bear") each weighted by a subjective
 *   probability. There is no Itô correction and no PRNG — the output
 *   is a deterministic weighted average. This is the right tool when
 *   the caller has a view on a small number of specific futures and
 *   wants the portfolio-level expected figures.
 *
 * Upside/downside asymmetry:
 *   The upside and downside sums are NOT symmetric around
 *   expected_return. A portfolio can have small expected return but
 *   large upside AND large downside (high dispersion), or small
 *   expected return with both sides modest (low dispersion). Reporting
 *   them separately lets callers see the distributional shape, not
 *   just the mean.
 *
 * upside_downside_ratio semantics:
 *   - finite positive value : common case; > 1 means more expected
 *                              upside than downside
 *   - INFINITY in the struct : downside ≈ 0, upside > 0 — the portfolio
 *                              has no modeled downside in these
 *                              scenarios
 *   - NAN in the struct      : both sides ≈ 0 — the ratio is genuinely
 *                              undefined (not "no upside")
 *
 *   In the JSON response both non-finite cases are null, so the reply
 *   stays strict JSON (RFC 8259). upside_potential and downside_risk
 *   tell them apart: upside > 0 with zero downside is the all-upside
 *   case.
 *
 * Benchmark shape: asset_id lookups are performed n_assets × 10 times,
 * once via linear scan and once via axutil_hash, so the linear-vs-hash
 * timing comparison is always visible in the response.
 * ============================================================================
 */

/**
 * @brief Asset Scenario Data
 */
typedef struct finbench_asset_scenario
{
    /** Asset identifier */
    int64_t asset_id;

    /** Current market price */
    double current_price;

    /** Target prices for each scenario */
    double scenario_prices[FINBENCH_MAX_SCENARIOS];

    /** Probability weights for each scenario */
    double probabilities[FINBENCH_MAX_SCENARIOS];

    /** Number of scenarios defined (after capping at FINBENCH_MAX_SCENARIOS) */
    int n_scenarios;

    /**
     * Raw scenario count as supplied in the JSON request, BEFORE capping.
     * When the caller sends more than FINBENCH_MAX_SCENARIOS scenarios the
     * parser only fills the first FINBENCH_MAX_SCENARIOS entries but records
     * the original count here so that finbench_calculate_scenarios can
     * fail fast with a specific error rather than silently dropping data.
     */
    int n_scenarios_requested;

    /** Position size (shares) */
    double position_size;

} finbench_asset_scenario_t;

/**
 * @brief Scenario Analysis Request
 */
typedef struct finbench_scenario_request
{
    /** Number of assets */
    int n_assets;

    /** Array of asset scenarios */
    finbench_asset_scenario_t *assets;

    /**
     * Tolerance for probability sum validation.
     * Each asset's scenario probabilities must sum to 1.0 within this
     * tolerance; the service rejects the whole request otherwise.
     * Default: 1e-4 (0.01%). The parser refuses a value outside (0, 0.1]:
     * a looser tolerance would hide real probability-sum bugs (e.g., three
     * scenarios at 0.3 each summing to 0.9). A direct C caller that leaves
     * it 0 gets the default.
     */
    double prob_tolerance;

    /** Request identifier */
    char *request_id;

    /**
     * First refused optional field, as the error_message to return; empty
     * when the request parsed cleanly. A field present with the wrong type
     * or an out-of-range value is refused rather than defaulted.
     */
    char input_error[FINBENCH_INPUT_ERROR_LEN];

} finbench_scenario_request_t;

/**
 * @brief Scenario Analysis Response
 */
typedef struct finbench_scenario_response
{
    /** Processing status */
    char *status;

    /** Expected portfolio return */
    double expected_return;

    /** Probability-weighted portfolio value */
    double weighted_value;

    /** Upside potential (expected gain in positive scenarios) */
    double upside_potential;

    /** Downside risk (expected loss in negative scenarios) */
    double downside_risk;

    /** Upside/Downside ratio */
    double upside_downside_ratio;

    /** Processing time in microseconds */
    long calc_time_us;

    /** Number of lookups performed */
    long lookups_performed;

    /** Lookups per second */
    double lookups_per_second;

    /** Memory used in KB */
    int memory_used_kb;

    /** Hash vs Linear comparison (if applicable) */
    char *lookup_method;

    /** Error message */
    char *error_message;

    /** Request ID echo */
    char *request_id;

} finbench_scenario_response_t;

/* ============================================================================
 * Service Metadata
 * ============================================================================
 */

/**
 * @brief Service Metadata Response
 */
typedef struct finbench_metadata_response
{
    /** Service name */
    char *service_name;

    /** Service version */
    char *version;

    /** Build date */
    char *build_date;

    /** Supported operations */
    char **operations;
    int n_operations;

    /** Hardware info */
    char *hardware_info;

    /** Memory available MB */
    int memory_available_mb;

    /** Memory constraint MB */
    int memory_constraint_mb;

    /** Max assets supported */
    int max_assets;

    /** Max simulations supported */
    int max_simulations;

} finbench_metadata_response_t;

/* ============================================================================
 * Function Declarations - Portfolio Variance
 * ============================================================================
 */

/**
 * @brief Create portfolio variance request from JSON
 */
AXIS2_EXTERN finbench_portfolio_variance_request_t* AXIS2_CALL
finbench_portfolio_variance_request_create_from_json(
    const axutil_env_t *env,
    const axis2_char_t *json_string);

/**
 * @brief Free portfolio variance request
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_portfolio_variance_request_free(
    finbench_portfolio_variance_request_t *request,
    const axutil_env_t *env);

/**
 * @brief Create portfolio variance response
 */
AXIS2_EXTERN finbench_portfolio_variance_response_t* AXIS2_CALL
finbench_portfolio_variance_response_create(
    const axutil_env_t *env);

/**
 * @brief Convert portfolio variance response to JSON
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_portfolio_variance_response_to_json(
    const finbench_portfolio_variance_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Free portfolio variance response
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_portfolio_variance_response_free(
    finbench_portfolio_variance_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Calculate portfolio variance (main operation)
 *
 * O(n²) matrix calculation: σ²_p = Σ_i Σ_j w_i * w_j * σ_ij
 */
AXIS2_EXTERN finbench_portfolio_variance_response_t* AXIS2_CALL
finbench_calculate_portfolio_variance(
    const axutil_env_t *env,
    finbench_portfolio_variance_request_t *request);

/**
 * @brief Process portfolio variance with pure JSON (HTTP/2 endpoint)
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_portfolio_variance_json_only(
    const axutil_env_t *env,
    const axis2_char_t *json_request);

/* ============================================================================
 * Function Declarations - Compose Covariance
 * ============================================================================
 */

/**
 * @brief Create compose-covariance request from JSON
 */
AXIS2_EXTERN finbench_compose_covariance_request_t* AXIS2_CALL
finbench_compose_covariance_request_create_from_json(
    const axutil_env_t *env,
    const axis2_char_t *json_string);

/**
 * @brief Free compose-covariance request
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_compose_covariance_request_free(
    finbench_compose_covariance_request_t *request,
    const axutil_env_t *env);

/**
 * @brief Create compose-covariance response
 */
AXIS2_EXTERN finbench_compose_covariance_response_t* AXIS2_CALL
finbench_compose_covariance_response_create(
    const axutil_env_t *env);

/**
 * @brief Convert compose-covariance response to JSON
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_compose_covariance_response_to_json(
    const finbench_compose_covariance_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Free compose-covariance response
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_compose_covariance_response_free(
    finbench_compose_covariance_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Compose Σ = D·R·D and check positive definiteness (main operation)
 */
AXIS2_EXTERN finbench_compose_covariance_response_t* AXIS2_CALL
finbench_compose_covariance(
    const axutil_env_t *env,
    finbench_compose_covariance_request_t *request);

/**
 * @brief Process compose-covariance with pure JSON (HTTP/2 endpoint)
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_compose_covariance_json_only(
    const axutil_env_t *env,
    const axis2_char_t *json_request);

/* ============================================================================
 * Function Declarations - Covariance From Returns
 * ============================================================================
 */

/**
 * @brief Create covariance-from-returns request from JSON
 */
AXIS2_EXTERN finbench_covariance_from_returns_request_t* AXIS2_CALL
finbench_covariance_from_returns_request_create_from_json(
    const axutil_env_t *env,
    const axis2_char_t *json_string);

/**
 * @brief Free covariance-from-returns request
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_covariance_from_returns_request_free(
    finbench_covariance_from_returns_request_t *request,
    const axutil_env_t *env);

/**
 * @brief Create covariance-from-returns response
 */
AXIS2_EXTERN finbench_covariance_from_returns_response_t* AXIS2_CALL
finbench_covariance_from_returns_response_create(const axutil_env_t *env);

/**
 * @brief Convert covariance-from-returns response to JSON
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_covariance_from_returns_response_to_json(
    const finbench_covariance_from_returns_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Free covariance-from-returns response
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_covariance_from_returns_response_free(
    finbench_covariance_from_returns_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Sample covariance of a return matrix (main operation)
 */
AXIS2_EXTERN finbench_covariance_from_returns_response_t* AXIS2_CALL
finbench_covariance_from_returns(
    const axutil_env_t *env,
    finbench_covariance_from_returns_request_t *request);

/**
 * @brief Process covariance-from-returns with pure JSON (HTTP/2 endpoint)
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_covariance_from_returns_json_only(
    const axutil_env_t *env,
    const axis2_char_t *json_request);

/* ============================================================================
 * Function Declarations - Monte Carlo
 * ============================================================================
 */

/**
 * @brief Create Monte Carlo request from JSON
 */
AXIS2_EXTERN finbench_monte_carlo_request_t* AXIS2_CALL
finbench_monte_carlo_request_create_from_json(
    const axutil_env_t *env,
    const axis2_char_t *json_string);

/**
 * @brief Free Monte Carlo request
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_monte_carlo_request_free(
    finbench_monte_carlo_request_t *request,
    const axutil_env_t *env);

/**
 * @brief Create Monte Carlo response
 */
AXIS2_EXTERN finbench_monte_carlo_response_t* AXIS2_CALL
finbench_monte_carlo_response_create(
    const axutil_env_t *env);

/**
 * @brief Convert Monte Carlo response to JSON
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_monte_carlo_response_to_json(
    const finbench_monte_carlo_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Free Monte Carlo response
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_monte_carlo_response_free(
    finbench_monte_carlo_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Run Monte Carlo simulation (main operation)
 */
AXIS2_EXTERN finbench_monte_carlo_response_t* AXIS2_CALL
finbench_run_monte_carlo(
    const axutil_env_t *env,
    finbench_monte_carlo_request_t *request);

/**
 * @brief Process Monte Carlo with pure JSON (HTTP/2 endpoint)
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_monte_carlo_json_only(
    const axutil_env_t *env,
    const axis2_char_t *json_request);

/* ============================================================================
 * Function Declarations - Scenario Analysis
 * ============================================================================
 */

/**
 * @brief Create scenario request from JSON
 */
AXIS2_EXTERN finbench_scenario_request_t* AXIS2_CALL
finbench_scenario_request_create_from_json(
    const axutil_env_t *env,
    const axis2_char_t *json_string);

/**
 * @brief Free scenario request
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_scenario_request_free(
    finbench_scenario_request_t *request,
    const axutil_env_t *env);

/**
 * @brief Create scenario response
 */
AXIS2_EXTERN finbench_scenario_response_t* AXIS2_CALL
finbench_scenario_response_create(
    const axutil_env_t *env);

/**
 * @brief Convert scenario response to JSON
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_scenario_response_to_json(
    const finbench_scenario_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Free scenario response
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_scenario_response_free(
    finbench_scenario_response_t *response,
    const axutil_env_t *env);

/**
 * @brief Calculate scenario analysis (main operation)
 */
AXIS2_EXTERN finbench_scenario_response_t* AXIS2_CALL
finbench_calculate_scenarios(
    const axutil_env_t *env,
    finbench_scenario_request_t *request);

/**
 * @brief Process scenario analysis with pure JSON (HTTP/2 endpoint)
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_scenario_json_only(
    const axutil_env_t *env,
    const axis2_char_t *json_request);

/* ============================================================================
 * Function Declarations - Service Metadata
 * ============================================================================
 */

/**
 * @brief Get service metadata as JSON
 */
/** Bytes kept when a request body is quoted in the log. */
#define FINBENCH_LOG_EXCERPT        200

/**
 * @brief Copy an untrusted string for logging with control characters
 * (CR, LF, escapes) replaced by '?'. Always NUL-terminates when out_len > 0.
 */
AXIS2_EXTERN void AXIS2_CALL
finbench_log_excerpt(const char *src, char *out, size_t out_len);

/**
 * @brief Route a pre-parsed JSON request to the right operation.
 *
 * For embedders that hold a json_object and no message context, such as a
 * statically linked Android adapter. Honours an "action" or "operation"
 * field; without one, infers the operation from the request's field names.
 * The caller owns both the request and the returned object.
 */
AXIS2_EXTERN json_object * AXIS2_CALL
finbench_dispatch_json_obj(
    const axutil_env_t *env,
    json_object *json_request);

AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_get_metadata_json(
    const axutil_env_t *env);

/* ============================================================================
 * Utility Functions
 * ============================================================================
 */

/**
 * @brief Get current memory usage in KB
 */
AXIS2_EXTERN int AXIS2_CALL
finbench_get_memory_usage_kb(void);

/**
 * @brief Get device/hardware info string
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_get_device_info(
    const axutil_env_t *env);

/**
 * @brief Generate test portfolio data (for benchmarking)
 *
 * Returns a portfolioVariance request for n_assets equally weighted assets,
 * or {"status":"FAILED","error_message":...} when n_assets is outside
 * [1, FINBENCH_MAX_ASSETS].
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_generate_test_portfolio_json(
    const axutil_env_t *env,
    int n_assets);

/**
 * @brief generateTestData from a JSON request: {"n_assets": 1-3000}.
 *
 * n_assets defaults to 100 when absent (or when json_string is NULL or
 * empty); a non-integer or out-of-range value is refused with a FAILED
 * response naming it. Caller frees the result with AXIS2_FREE.
 */
AXIS2_EXTERN axis2_char_t* AXIS2_CALL
finbench_generate_test_data_json_only(
    const axutil_env_t *env,
    const axis2_char_t *json_string);

#ifdef __cplusplus
}
#endif

#endif /* FINANCIAL_BENCHMARK_SERVICE_H */
