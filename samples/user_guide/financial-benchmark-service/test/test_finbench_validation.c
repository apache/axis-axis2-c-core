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
 * @file test_finbench_validation.c
 * @brief Request validation tests for the Financial Benchmark Service.
 *
 * Each case sends one JSON request through an operation's *_json_only entry
 * point -- the same parse, validate, compute and serialise path that the
 * HTTP service and the MCP binary use -- and checks the reply:
 *
 *   - a refusal must come back as status FAILED with an error_message that
 *     contains the expected text, so the caller is told which field was
 *     wrong rather than given a result computed from a substituted value;
 *   - a valid request must still come back SUCCESS.
 *
 * Needs no server, network or Axis2/C repository: it links the service
 * source directly. Run it with `make check` in this sample's build
 * directory, or see the README for a one-line build.
 */

#include <stdio.h>
#include <string.h>

#include <json-c/json.h>
#include <axutil_env.h>
#include <axutil_log.h>

#include "financial_benchmark_service.h"

typedef enum { PV, CC, CFR, MC, SA, GTD } finbench_op_t;

static const char *op_names[] = {
    "portfolioVariance", "composeCovariance", "covarianceFromReturns",
    "monteCarlo", "scenarioAnalysis", "generateTestData"
};

typedef struct {
    finbench_op_t op;
    const char *request;
    /* NULL: must succeed. Otherwise a substring of the expected
     * error_message, and the status must be FAILED. */
    const char *refusal;
} finbench_case_t;

/* Fragments reused by many cases. */
#define PV_MATRIX  "\"covariance_matrix\":[0.04,0.01,0.01,0.09]"
#define CFR_RETS   "\"returns\":[[0.01,0.02,-0.01,0.0],[0.02,0.01,0.0,-0.02]]"
#define MC_SMALL   "\"n_simulations\":1000,\"n_periods\":12,\"random_seed\":42"
#define MC_BOOK    "\"weights\":[0.5,0.5],\"covariance_matrix\":[0.04,0.01,0.01,0.09]"
#define SA_SCEN    "\"scenarios\":[{\"price\":110.0,\"probability\":0.5}," \
                   "{\"price\":90.0,\"probability\":0.5}]"
#define SA_ASSET   "{\"asset_id\":1,\"current_price\":100.0,\"position_size\":10," SA_SCEN "}"

static const finbench_case_t cases[] = {
    /* ---- Valid requests still succeed ------------------------------- */
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX "}", NULL },
    { PV,  "{\"n_assets\":2,\"weights\":[0.5,0.5],\"covariance_matrix\":[[0.04,0.01],[0.01,0.09]],"
           "\"normalize_weights\":true,\"covariance_basis\":\"per_period\",\"n_periods_per_year\":252}", NULL },
    { PV,  "{\"n_assets\":2.0,\"weights\":[0.5,0.5]," PV_MATRIX "}", NULL },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"asset_ids\":[\"A\",\"B\"]}", NULL },
    { CC,  "{\"n_assets\":2,\"volatilities\":[0.2,0.3],\"correlation_matrix\":[[1,0.3],[0.3,1]],"
           "\"check_positive_definite\":false}", NULL },
    { CFR, "{" CFR_RETS "}", NULL },
    { CFR, "{" CFR_RETS ",\"n_assets\":2,\"n_obs\":4,\"asset_ids\":[\"A\",\"B\"]}", NULL },
    { CFR, "{\"returns\":[0.01,0.02,-0.01,0.0,0.02,0.01,0.0,-0.02],\"n_assets\":2,\"n_obs\":4}", NULL },
    { MC,  "{}", NULL },
    { MC,  "{" MC_SMALL ",\"initial_value\":1000,\"expected_return\":-0.02,\"volatility\":0,"
           "\"percentiles\":[0.01,0.05,0.1]}", NULL },
    { MC,  "{\"n_simulations\":1000.0,\"n_periods\":12,\"random_seed\":4294967295}", NULL },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_intensity\":0,\"jump_mean\":0,\"jump_vol\":0}", NULL },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_intensity\":2.5,\"jump_mean\":-0.05,\"jump_vol\":0.1}", NULL },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"expected_returns\":[0.05,0.07],\"normalize_weights\":true}", NULL },
    { SA,  "{\"assets\":[" SA_ASSET "]}", NULL },
    { SA,  "{\"n_assets\":1,\"prob_tolerance\":0.001,\"assets\":[" SA_ASSET "]}", NULL },
    { GTD, "{}", NULL },
    { GTD, "{\"n_assets\":3}", NULL },
    { GTD, "{\"n_assets\":3000}", NULL },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"request_id\":\"pv-1\"}", NULL },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"request_id\":\"\"}", NULL },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"request_id\":\"cc-1\"}", NULL },
    { CFR, "{" CFR_RETS ",\"request_id\":\"cfr-1\"}", NULL },
    { MC,  "{" MC_SMALL ",\"request_id\":\"mc-1\"}", NULL },
    { SA,  "{\"request_id\":\"sa-1\",\"assets\":[" SA_ASSET "]}", NULL },
    { MC,  "{" MC_SMALL ",\"model\":\"gbm\"}", NULL },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_mean\":-0.05}", NULL },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"model\":\"merton\",\"jump_intensity\":1,\"jump_vol\":0.08}", NULL },

    /* ---- Refusals: earlier change (defaulted or dropped fields) ------- */
    { MC,  "{\"model\":\"GBM2\"}", "model must be \"gbm\" or \"merton\"" },
    { MC,  "{\"model\":\"MERTON\"}", "model must be \"gbm\" or \"merton\"" },
    { MC,  "{\"model\":1}", "model must be \"gbm\" or \"merton\"" },
    { MC,  "{\"percentiles\":0.05}", "percentiles must be an array" },
    { MC,  "{\"percentiles\":[0.01,0.02,0.03,0.04,0.05,0.06,0.07,0.08,0.09]}",
           "percentiles has 9 entries; the maximum is 8" },
    { MC,  "{\"percentiles\":[0.05,1.5]}", "percentiles[1] = 1.5 must be strictly between 0 and 1" },
    { MC,  "{\"percentiles\":[\"0.05\"]}", "percentiles[0] must be a number" },
    { SA,  "{\"prob_tolerance\":0.5,\"assets\":[" SA_ASSET "]}", "prob_tolerance = 0.5 must be > 0 and <= 0.1" },
    { SA,  "{\"prob_tolerance\":0,\"assets\":[" SA_ASSET "]}", "prob_tolerance = 0 must be > 0 and <= 0.1" },
    { SA,  "{\"prob_tolerance\":\"0.01\",\"assets\":[" SA_ASSET "]}", "prob_tolerance must be a number" },
    { SA,  "{\"use_hash_lookup\":true,\"assets\":[" SA_ASSET "]}", "use_hash_lookup is not supported" },
    { SA,  "{\"n_assets\":2,\"assets\":[" SA_ASSET "]}", "n_assets must equal the number of entries in assets (1)" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"check_positive_definite\":\"false\"}",
           "check_positive_definite must be true or false" },
    { CFR, "{" CFR_RETS ",\"check_positive_definite\":\"false\"}", "check_positive_definite must be true or false" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"asset_ids\":[\"X\"]}",
           "asset_ids has 1 entries but n_assets is 2" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"asset_ids\":[\"X\",2]}", "asset_ids[1] must be a string" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"asset_ids\":\"X,Y\"}",
           "asset_ids must be an array of 2 strings" },
    { CFR, "{" CFR_RETS ",\"asset_ids\":[\"A\",\"B\",\"C\"]}", "asset_ids has 3 entries but n_assets is 2" },
    { CFR, "{" CFR_RETS ",\"asset_ids\":[\"A\",null]}", "asset_ids[1] must be a string" },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"covariance_basis\":\"daily\"}",
           "covariance_basis must be \"annualized\" or \"per_period\"" },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"covariance_basis\":1}",
           "covariance_basis must be \"annualized\" or \"per_period\"" },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"covariance_basis\":\"annualized\",\"n_periods_per_year\":252}",
           "covariance_basis is \"annualized\" but n_periods_per_year is 252" },

    /* ---- Refusals: Merton parameters out of range ------------------- */
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_intensity\":-1}", "jump_intensity must be a finite number >= 0" },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_vol\":-0.05}", "jump_vol must be a finite number >= 0" },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_mean\":800}", "jump_mean + jump_vol^2/2 is too large" },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_vol\":40}", "jump_mean + jump_vol^2/2 is too large" },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"model\":\"merton\",\"jump_intensity\":-2}",
           "jump_intensity must be a finite number >= 0" },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_intensity\":\"1\"}", "jump_intensity must be a finite number" },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_mean\":null}", "jump_mean must be a finite number" },
    { MC,  "{" MC_SMALL ",\"model\":\"merton\",\"jump_vol\":NaN}", "jump_vol must be a finite number" },

    /* ---- Refusals: jump parameters without model "merton" ----------- */
    { MC,  "{" MC_SMALL ",\"jump_intensity\":2}", "jump_intensity applies only to model \"merton\"" },
    { MC,  "{" MC_SMALL ",\"jump_mean\":-0.05}", "jump_mean applies only to model \"merton\"" },
    { MC,  "{" MC_SMALL ",\"jump_vol\":0.1}", "jump_vol applies only to model \"merton\"" },
    { MC,  "{" MC_SMALL ",\"jump_vol\":-1}", "jump_vol applies only to model \"merton\"" },
    { MC,  "{" MC_SMALL ",\"model\":\"gbm\",\"jump_intensity\":0}", "jump_intensity applies only to model \"merton\"" },
    { MC,  "{" MC_SMALL ",\"model\":\"gbm\",\"jump_mean\":\"x\"}", "jump_mean applies only to model \"merton\"" },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"jump_intensity\":1}", "jump_intensity applies only to model \"merton\"" },
    { MC,  "{\"jump_vol\":0.1,\"model\":\"gbm\"}", "jump_vol applies only to model \"merton\"" },

    /* ---- Refusals: request_id that is not a string ------------------ */
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"request_id\":42}", "request_id must be a string" },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"request_id\":null}", "request_id must be a string" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":0.5,\"request_id\":true}", "request_id must be a string" },
    { CFR, "{" CFR_RETS ",\"request_id\":[\"a\"]}", "request_id must be a string" },
    { MC,  "{" MC_SMALL ",\"request_id\":1.5}", "request_id must be a string" },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"request_id\":{\"id\":1}}", "request_id must be a string" },
    { SA,  "{\"request_id\":7,\"assets\":[" SA_ASSET "]}", "request_id must be a string" },

    /* ---- Refusals: generateTestData n_assets ------------------------ */
    { GTD, "{\"n_assets\":0}", "n_assets must be an integer in [1, 3000]" },
    { GTD, "{\"n_assets\":3001}", "n_assets must be an integer in [1, 3000]" },
    { GTD, "{\"n_assets\":-5}", "n_assets must be an integer in [1, 3000]" },
    { GTD, "{\"n_assets\":\"50\"}", "n_assets must be an integer" },
    { GTD, "{\"n_assets\":2.5}", "n_assets must be an integer" },
    { GTD, "[50]", "generateTestData takes a JSON object" },

    /* ---- Refusals: numbers sent as strings or other non-numbers ----- */
    { PV,  "{\"n_assets\":\"2\",\"weights\":[0.5,0.5]," PV_MATRIX "}", "n_assets must be an integer" },
    { PV,  "{\"n_assets\":0,\"weights\":[0.5,0.5]," PV_MATRIX "}", "n_assets must be an integer in [1, 3000]" },
    { PV,  "{\"weights\":[\"0.5\",0.5]," PV_MATRIX "}", "weights[0] must be a number" },
    { PV,  "{\"weights\":[0.5,null]," PV_MATRIX "}", "weights[1] must be a number" },
    { PV,  "{\"weights\":[0.5,0.5],\"covariance_matrix\":[0.04,\"0.01\",0.01,0.09]}", "covariance_matrix[1] must be a number" },
    { PV,  "{\"weights\":[0.5,0.5],\"covariance_matrix\":[[0.04,0.01],[true,0.09]]}",
           "covariance_matrix[1][0] must be a number" },
    { PV,  "{\"weights\":[0.5,0.5]," PV_MATRIX ",\"normalize_weights\":\"true\"}", "normalize_weights must be true or false" },
    { CC,  "{\"n_assets\":\"2\",\"volatilities\":[0.2,0.3],\"correlation\":0.5}", "n_assets must be an integer" },
    { CC,  "{\"volatilities\":[0.2,\"0.3\"],\"correlation\":0.5}", "volatilities[1] must be a number" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation\":\"0.5\"}", "correlation must be a finite number" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation_matrix\":[1,0.3,\"0.3\",1]}", "correlation_matrix[2] must be a number" },
    { CC,  "{\"volatilities\":[0.2,0.3],\"correlation_matrix\":[[1,0.3],[0.3,\"1\"]]}",
           "correlation_matrix[1][1] must be a number" },
    { CFR, "{\"returns\":[0.01,0.02,-0.01,0.0,0.02,0.01,0.0,-0.02],\"n_assets\":\"2\",\"n_obs\":4}",
           "n_assets must be an integer" },
    { CFR, "{\"returns\":[0.01,0.02,-0.01,0.0,0.02,0.01,0.0,-0.02],\"n_assets\":2,\"n_obs\":\"4\"}",
           "n_obs must be an integer" },
    { CFR, "{" CFR_RETS ",\"n_assets\":3}", "n_assets is 3 but returns has 2 rows" },
    { CFR, "{" CFR_RETS ",\"n_obs\":5}", "n_obs is 5 but the first returns row has 4 entries" },
    { CFR, "{" CFR_RETS ",\"n_obs\":\"4\"}", "n_obs must be an integer" },
    { MC,  "{\"n_simulations\":\"1000\"}", "n_simulations must be an integer" },
    { MC,  "{\"n_simulations\":2000000}", "n_simulations must be an integer in [1, 1000000]" },
    { MC,  "{\"n_periods\":1.5}", "n_periods must be an integer" },
    { MC,  "{\"n_periods\":0}", "n_periods must be an integer in [1, 100000]" },
    { MC,  "{" MC_SMALL ",\"initial_value\":\"1000000\"}", "initial_value must be a finite number" },
    { MC,  "{" MC_SMALL ",\"expected_return\":\"0.08\"}", "expected_return must be a finite number" },
    { MC,  "{" MC_SMALL ",\"volatility\":\"0.2\"}", "volatility must be a finite number" },
    { MC,  "{" MC_SMALL ",\"volatility\":Infinity}", "volatility must be a finite number" },
    { MC,  "{\"n_simulations\":1000,\"random_seed\":\"42\"}", "random_seed must be an integer" },
    { MC,  "{\"n_simulations\":1000,\"random_seed\":-1}", "random_seed must be an integer in [0, 4294967295]" },
    { MC,  "{" MC_SMALL ",\"weights\":[0.5,\"0.5\"],\"covariance_matrix\":[0.04,0.01,0.01,0.09]}",
           "weights[1] must be a number" },
    { MC,  "{" MC_SMALL ",\"weights\":[0.5,0.5],\"covariance_matrix\":[0.04,0.01,\"0.01\",0.09]}",
           "covariance_matrix[2] must be a number" },
    { MC,  "{" MC_SMALL ",\"weights\":[0.5,0.5],\"covariance_matrix\":[[0.04,0.01],[0.01,null]]}",
           "covariance_matrix[1][1] must be a number" },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"expected_returns\":[0.05,\"0.07\"]}", "expected_returns[1] must be a number" },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"normalize_weights\":\"yes\"}", "normalize_weights must be true or false" },
    { MC,  "{" MC_SMALL "," MC_BOOK ",\"n_assets\":\"2\"}", "n_assets must be an integer" },
    { SA,  "{\"n_assets\":\"1\",\"assets\":[" SA_ASSET "]}", "n_assets must be an integer" },
    { SA,  "{\"assets\":[{\"asset_id\":\"1\",\"current_price\":100.0,\"position_size\":10," SA_SCEN "}]}",
           "assets[0].asset_id must be an integer" },
    { SA,  "{\"assets\":[{\"current_price\":\"100\",\"position_size\":10," SA_SCEN "}]}",
           "assets[0].current_price must be a number" },
    { SA,  "{\"assets\":[" SA_ASSET ",{\"current_price\":50,\"position_size\":\"10\"," SA_SCEN "}]}",
           "assets[1].position_size must be a number" },
    { SA,  "{\"assets\":[{\"current_price\":100,\"position_size\":10,\"scenarios\":"
           "[{\"price\":\"110\",\"probability\":0.5},{\"price\":90,\"probability\":0.5}]}]}",
           "assets[0].scenarios[0].price must be a number" },
    { SA,  "{\"assets\":[{\"current_price\":100,\"position_size\":10,\"scenarios\":"
           "[{\"price\":110,\"probability\":0.5},{\"price\":90,\"probability\":\"0.5\"}]}]}",
           "assets[0].scenarios[1].probability must be a number" },
};

static axis2_char_t *
call_op(const axutil_env_t *env, finbench_op_t op, const char *request)
{
    switch (op) {
    case PV:  return finbench_portfolio_variance_json_only(env, request);
    case CC:  return finbench_compose_covariance_json_only(env, request);
    case CFR: return finbench_covariance_from_returns_json_only(env, request);
    case MC:  return finbench_monte_carlo_json_only(env, request);
    case SA:  return finbench_scenario_json_only(env, request);
    case GTD: return finbench_generate_test_data_json_only(env, request);
    }
    return NULL;
}

static const char *
str_field(json_object *obj, const char *key)
{
    json_object *v = NULL;
    if (!obj || !json_object_object_get_ex(obj, key, &v) ||
        !json_object_is_type(v, json_type_string))
        return NULL;
    return json_object_get_string(v);
}

/* generateTestData succeeds by returning a portfolioVariance request, not a
 * status. Check its shape, then check that portfolioVariance accepts it. */
static const char *
check_test_data(const axutil_env_t *env, json_object *reply, const char *raw)
{
    static char why[160];
    json_object *v = NULL;
    axis2_char_t *pv;
    json_object *pv_reply;
    int ok;

    if (str_field(reply, "status"))
        return "expected a generated portfolio, got a status";
    if (!json_object_object_get_ex(reply, "weights", &v) ||
        !json_object_is_type(v, json_type_array))
        return "generated portfolio has no weights array";

    pv = finbench_portfolio_variance_json_only(env, raw);
    pv_reply = pv ? json_tokener_parse(pv) : NULL;
    ok = pv_reply && str_field(pv_reply, "status") &&
         strcmp(str_field(pv_reply, "status"), FINBENCH_STATUS_SUCCESS) == 0;
    snprintf(why, sizeof(why), "portfolioVariance refused the generated portfolio: %s",
             pv_reply && str_field(pv_reply, "error_message")
                 ? str_field(pv_reply, "error_message") : "(no message)");
    if (pv_reply) json_object_put(pv_reply);
    if (pv) AXIS2_FREE(env->allocator, pv);
    return ok ? NULL : why;
}

/* NULL when the reply matches the case; otherwise why it does not. */
static const char *
check_case(const axutil_env_t *env, const finbench_case_t *c, const char *raw)
{
    static char why[512];
    json_object *reply = raw ? json_tokener_parse(raw) : NULL;
    const char *status, *msg, *result = NULL;

    if (!reply) {
        snprintf(why, sizeof(why), "reply is not JSON: %.200s", raw ? raw : "(null)");
        return why;
    }
    status = str_field(reply, "status");
    msg = str_field(reply, "error_message");

    if (!c->refusal && c->op == GTD) {
        result = check_test_data(env, reply, raw);
    } else if (!c->refusal) {
        const char *sent_id = NULL, *echoed_id;
        json_object *req = json_tokener_parse(c->request);

        sent_id = str_field(req, "request_id");
        echoed_id = str_field(reply, "request_id");
        if (!status || strcmp(status, FINBENCH_STATUS_SUCCESS) != 0) {
            snprintf(why, sizeof(why), "expected SUCCESS, got %s: %.300s",
                     status ? status : "no status", msg ? msg : "(no message)");
            result = why;
        } else if (sent_id && (!echoed_id || strcmp(sent_id, echoed_id) != 0)) {
            /* A request_id sent must come back as the same string. */
            snprintf(why, sizeof(why), "request_id \"%s\" echoed as %s",
                     sent_id, echoed_id ? echoed_id : "(absent or not a string)");
            result = why;
        }
        if (req) json_object_put(req);
    } else if (!status || strcmp(status, FINBENCH_STATUS_FAILED) != 0) {
        snprintf(why, sizeof(why), "expected FAILED (\"%s\"), got %s",
                 c->refusal, status ? status : "no status");
        result = why;
    } else if (!msg || !strstr(msg, c->refusal)) {
        snprintf(why, sizeof(why), "expected a message containing \"%s\", got: %.300s",
                 c->refusal, msg ? msg : "(no message)");
        result = why;
    }
    json_object_put(reply);
    return result;
}

int main(void)
{
    axutil_env_t *env = axutil_env_create_all("/dev/null",
                                              AXIS2_LOG_LEVEL_CRITICAL);
    size_t i, n = sizeof(cases) / sizeof(cases[0]);
    int failures = 0;

    if (!env) {
        fprintf(stderr, "could not create the Axis2/C environment\n");
        return 1;
    }

    printf("1..%zu\n", n);
    for (i = 0; i < n; i++) {
        const finbench_case_t *c = &cases[i];
        axis2_char_t *raw = call_op(env, c->op, c->request);
        const char *why = check_case(env, c, raw);

        if (why) {
            failures++;
            printf("not ok %zu - %s %s\n#   request: %s\n#   %s\n", i + 1,
                   op_names[c->op], c->refusal ? "refuses" : "accepts",
                   c->request, why);
        } else {
            printf("ok %zu - %s %s: %s\n", i + 1, op_names[c->op],
                   c->refusal ? "refuses" : "accepts",
                   c->refusal ? c->refusal : "valid request");
        }
        if (raw) AXIS2_FREE(env->allocator, raw);
    }

    printf("# %zu cases, %d failed\n", n, failures);
    axutil_env_free(env);
    return failures ? 1 : 0;
}
