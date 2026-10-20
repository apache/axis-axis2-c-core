/*
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License.  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file fuzz_finbench.c
 * @brief OSS-Fuzz target for the Financial Benchmark Service
 *
 * This fuzzer exercises the complete request→compute→response path
 * of the financial benchmark service with random/malformed inputs:
 *
 * - portfolioVariance: O(n²) covariance matrix computation
 *   Tests: integer overflow in n_assets*n_assets, weight normalization
 *   div-by-zero, negative variance sqrt, array bounds
 *
 * - composeCovariance: Sigma = D*R*D composition, correlation validation,
 *   Cholesky positive-definite check
 *   Tests: out-of-range and NaN correlations, asymmetric and ragged
 *   matrices, non-positive pivots, uniform rho below -1/(n-1)
 *
 * - covarianceFromReturns: sample covariance of a return matrix
 *   Tests: 2D and flat shape inference, nulls as missing values, ragged
 *   rows, non-numeric elements, samples too small for Bessel's correction,
 *   zero-variance assets, rank-deficient samples
 *
 * - monteCarlo: GBM simulation with exp() overflow guard
 *   Tests: extreme volatility → exp() overflow, zero volatility,
 *   negative expected return, 1-simulation edge case, percentile
 *   out-of-bounds
 *
 * - scenarioAnalysis: hash table O(1) vs O(n) benchmark
 *   Tests: probability sum validation, zero prices, hash key
 *   collision, empty asset list
 *
 * - generateTestData: synthetic portfolio generator
 *   Tests: n_assets type and range refusals, non-object requests; every
 *   portfolio it generates must be accepted by portfolioVariance
 *
 * The fuzzer feeds raw bytes as JSON to the service's request parsers,
 * which must handle any input without crashing. This catches the same
 * class of bugs that the pandemic stress test exercises but with far
 * more input diversity — millions of random inputs per day on OSS-Fuzz
 * infrastructure.
 *
 * Attack vectors:
 * - Malformed JSON (missing fields, wrong types, nested garbage)
 * - Extreme numeric values (INT_MAX, -0.0, NaN, Inf in JSON)
 * - Oversized arrays (n_assets near MAX, huge covariance matrices)
 * - Empty/null strings for request_id
 * - Memory exhaustion from large n_simulations
 */

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <json-c/json.h>

#include <axutil_env.h>
#include <axutil_error_default.h>
#include <axutil_log_default.h>
#include <axutil_thread_pool.h>

/* Include the financial benchmark service header */
#include "../samples/user_guide/financial-benchmark-service/src/financial_benchmark_service.h"

static axutil_env_t *create_env(void)
{
    axutil_allocator_t *allocator = axutil_allocator_init(NULL);
    axutil_error_t *error = axutil_error_create(allocator);
    axutil_log_t *log = axutil_log_create(allocator, NULL, NULL);
    axutil_thread_pool_t *pool = axutil_thread_pool_init(allocator);
    return axutil_env_create_with_error_log_thread_pool(allocator, error, log, pool);
}

/**
 * Main fuzzer entry point — called millions of times with random data.
 * The data is treated as a JSON string and fed to each service parser.
 */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static axutil_env_t *env = NULL;
    if (!env) {
        env = create_env();
        if (!env) return 0;
    }

    /* Skip empty or oversized inputs (OSS-Fuzz best practice) */
    if (size == 0 || size > 1024 * 1024) {
        return 0;
    }

    /* Null-terminate the input for JSON parsing */
    char *json_str = (char *)malloc(size + 1);
    if (!json_str) return 0;
    memcpy(json_str, data, size);
    json_str[size] = '\0';

    /*
     * Exercise 1: Portfolio Variance request parsing + computation.
     * This hits the O(n²) covariance path, weight normalization,
     * and the variance→sqrt guard.
     */
    {
        finbench_portfolio_variance_request_t *req =
            finbench_portfolio_variance_request_create_from_json(env, json_str);
        if (req) {
            finbench_portfolio_variance_response_t *resp =
                finbench_calculate_portfolio_variance(env, req);
            if (resp) {
                /* Exercise response serialization */
                axis2_char_t *json_out =
                    finbench_portfolio_variance_response_to_json(resp, env);
                if (json_out) {
                    AXIS2_FREE(env->allocator, json_out);
                }
                finbench_portfolio_variance_response_free(resp, env);
            }
            finbench_portfolio_variance_request_free(req, env);
        }
    }

    /*
     * Exercise 1b: composeCovariance parsing + Sigma = D*R*D + Cholesky.
     * This hits the correlation range/symmetry validation, the ragged-2D
     * shape sentinel, and the pivot check (NaN and non-PD inputs).
     */
    {
        finbench_compose_covariance_request_t *req =
            finbench_compose_covariance_request_create_from_json(env, json_str);
        if (req) {
            finbench_compose_covariance_response_t *resp =
                finbench_compose_covariance(env, req);
            if (resp) {
                axis2_char_t *json_out =
                    finbench_compose_covariance_response_to_json(resp, env);
                if (json_out) {
                    AXIS2_FREE(env->allocator, json_out);
                }
                finbench_compose_covariance_response_free(resp, env);
            }
            finbench_compose_covariance_request_free(req, env);
        }
    }

    /*
     * Exercise 1c: covarianceFromReturns parsing + sample covariance.
     * This hits the 2D/flat shape inference, the null-as-missing path, the
     * complete-case mask, the zero-variance and rank-deficiency refusals,
     * and the same Cholesky pivot check from a different input shape.
     */
    {
        finbench_covariance_from_returns_request_t *req =
            finbench_covariance_from_returns_request_create_from_json(env, json_str);
        if (req) {
            /* Parsing is fuzzed for every input; the estimator itself runs
             * only on small samples. It is O(n_assets^2 * n_obs), and the
             * dimensions must not be trimmed here: they are what the shape
             * validation checks against. */
            finbench_covariance_from_returns_response_t *resp =
                ((long)req->n_assets * req->n_obs <= 4096)
                    ? finbench_covariance_from_returns(env, req) : NULL;
            if (resp) {
                axis2_char_t *json_out =
                    finbench_covariance_from_returns_response_to_json(resp, env);
                if (json_out) {
                    AXIS2_FREE(env->allocator, json_out);
                }
                finbench_covariance_from_returns_response_free(resp, env);
            }
            finbench_covariance_from_returns_request_free(req, env);
        }
    }

    /*
     * Exercise 2: Monte Carlo request parsing + GBM simulation.
     * This hits the exp() overflow guard, percentile clamping,
     * CVaR div-by-zero guard, and the xorshift128+ PRNG.
     */
    {
        finbench_monte_carlo_request_t *req =
            finbench_monte_carlo_request_create_from_json(env, json_str);
        if (req) {
            /* Cap simulations for fuzzing performance — don't burn
             * CPU on 1M sims for each of millions of fuzz inputs */
            if (req->n_simulations > 100) req->n_simulations = 100;
            if (req->n_periods > 50) req->n_periods = 50;

            finbench_monte_carlo_response_t *resp =
                finbench_run_monte_carlo(env, req);
            if (resp) {
                axis2_char_t *json_out =
                    finbench_monte_carlo_response_to_json(resp, env);
                if (json_out) {
                    AXIS2_FREE(env->allocator, json_out);
                }
                finbench_monte_carlo_response_free(resp, env);
            }
            finbench_monte_carlo_request_free(req, env);
        }
    }

    /*
     * Exercise 3: Scenario Analysis request parsing + hash benchmark.
     * This hits the hash table key management, probability validation,
     * and the O(n) vs O(1) benchmark paths.
     */
    {
        finbench_scenario_request_t *req =
            finbench_scenario_request_create_from_json(env, json_str);
        if (req) {
            finbench_scenario_response_t *resp =
                finbench_calculate_scenarios(env, req);
            if (resp) {
                axis2_char_t *json_out =
                    finbench_scenario_response_to_json(resp, env);
                if (json_out) {
                    AXIS2_FREE(env->allocator, json_out);
                }
                finbench_scenario_response_free(resp, env);
            }
            finbench_scenario_request_free(req, env);
        }
    }

    /*
     * Exercise 4: generateTestData, through its json_only entry point
     * (parsing and generation are one call). Every input reaches the
     * refusals; generation itself runs only for a small explicit n_assets,
     * since its output is O(n_assets^2) -- 100 assets when absent, ~200 MB
     * at the 3000 maximum. A portfolio it does generate must be one portfolioVariance
     * accepts; anything else is a bug, so the target aborts.
     */
    {
        json_object *probe = json_tokener_parse(json_str);
        json_object *n = NULL;
        int large = 0;

        if (probe && json_object_is_type(probe, json_type_object)) {
            if (!json_object_object_get_ex(probe, "n_assets", &n))
                large = 1;
            else if (json_object_is_type(n, json_type_int) ||
                     json_object_is_type(n, json_type_double)) {
                double d = json_object_get_double(n);
                large = d > 64.0 && d <= (double)FINBENCH_MAX_ASSETS &&
                        d == (double)(int64_t)d;
            }
        }
        if (probe) json_object_put(probe);

        if (!large) {
            axis2_char_t *out =
                finbench_generate_test_data_json_only(env, json_str);
            json_object *reply = out ? json_tokener_parse(out) : NULL;

            if (reply && !json_object_object_get_ex(reply, "status", NULL)) {
                axis2_char_t *pv = finbench_portfolio_variance_json_only(env, out);
                json_object *pv_reply = pv ? json_tokener_parse(pv) : NULL;
                json_object *st = NULL;

                if (!pv_reply ||
                    !json_object_object_get_ex(pv_reply, "status", &st) ||
                    !json_object_is_type(st, json_type_string) ||
                    strcmp(json_object_get_string(st), FINBENCH_STATUS_SUCCESS) != 0)
                    abort();
                json_object_put(pv_reply);
                AXIS2_FREE(env->allocator, pv);
            }
            if (reply) json_object_put(reply);
            if (out) AXIS2_FREE(env->allocator, out);
        }
    }

    free(json_str);
    return 0;
}
