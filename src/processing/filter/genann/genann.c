/*
 * GENANN - Minimal C Artificial Neural Network
 *
 * Copyright (c) 2015, 2016 Lewis Van Winkle
 *
 * http://CodePlea.com
 *
 * This software is provided 'as-is', without any express or implied
 * warranty. In no event will the authors be held liable for any damages
 * arising from the use of this software.
 *
 * Permission is granted to anyone to use this software for any purpose,
 * including commercial applications, and to alter it and redistribute it
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not
 *    claim that you wrote the original software. If you use this software
 *    in a product, an acknowledgement in the product documentation would be
 *    appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be
 *    misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
 *
 */

#include "genann.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOOKUP_SIZE 4096

double genann_act_sigmoid(double a) {
    if (a < -45.0) return 0.0;
    if (a > 45.0) return 1.0;
    return 1.0 / (1.0 + exp(-a));
}


static pthread_once_t g_genann_sigmoid_once = PTHREAD_ONCE_INIT;
static const double g_genann_sigmoid_min = -15.0;
static const double g_genann_sigmoid_max = 15.0;
static double g_genann_sigmoid_interval = 0.0;
static double g_genann_sigmoid_lookup[LOOKUP_SIZE];

static void genann_init_sigmoid_lookup(void) {
    g_genann_sigmoid_interval = (g_genann_sigmoid_max - g_genann_sigmoid_min) / LOOKUP_SIZE;
    for (int i = 0; i < LOOKUP_SIZE; ++i) {
        g_genann_sigmoid_lookup[i] = genann_act_sigmoid(g_genann_sigmoid_min + g_genann_sigmoid_interval * i);
    }
}

double genann_act_sigmoid_cached(double a) {
    /* If you're optimizing for memory usage, just
     * delete this entire function and replace references
     * of genann_act_sigmoid_cached to genann_act_sigmoid
     */
    pthread_once(&g_genann_sigmoid_once, genann_init_sigmoid_lookup);

    if (isnan(a)) return 0.5;
    if (a <= g_genann_sigmoid_min) return g_genann_sigmoid_lookup[0];
    if (a >= g_genann_sigmoid_max) return g_genann_sigmoid_lookup[LOOKUP_SIZE - 1];

    int i = (int)((a - g_genann_sigmoid_min) / g_genann_sigmoid_interval + 0.5);
    if (i <= 0) return g_genann_sigmoid_lookup[0];
    if (i >= LOOKUP_SIZE) return g_genann_sigmoid_lookup[LOOKUP_SIZE - 1];
    return g_genann_sigmoid_lookup[i];
}


double genann_act_threshold(double a) {
    return a > 0;
}


double genann_act_linear(double a) {
    return a;
}


static genann *genann_alloc_uninitialized(int inputs, int hidden_layers, int hidden, int outputs) {
    if (hidden_layers < 0 || hidden_layers > 1024) return 0;
    if (inputs < 1 || inputs > 65536) return 0;
    if (outputs < 1 || outputs > 65536) return 0;
    if (hidden_layers > 0 && (hidden < 1 || hidden > 65536)) return 0;
    if (hidden_layers == 0) hidden = 0;

    const uint64_t hidden_weights_u64 = hidden_layers
        ? ((uint64_t)inputs + 1u) * (uint64_t)hidden
          + ((uint64_t)hidden_layers - 1u) * ((uint64_t)hidden + 1u) * (uint64_t)hidden
        : 0u;
    const uint64_t output_weights_u64 =
        (hidden_layers ? ((uint64_t)hidden + 1u) : ((uint64_t)inputs + 1u)) * (uint64_t)outputs;
    const uint64_t total_weights_u64 = hidden_weights_u64 + output_weights_u64;
    const uint64_t total_neurons_u64 =
        (uint64_t)inputs + (uint64_t)hidden * (uint64_t)hidden_layers + (uint64_t)outputs;
    const uint64_t total_doubles_u64 =
        total_weights_u64 + total_neurons_u64 + (total_neurons_u64 - (uint64_t)inputs);
    if (total_weights_u64 > (uint64_t)INT_MAX
     || total_neurons_u64 > (uint64_t)INT_MAX
     || total_doubles_u64 > ((uint64_t)INT_MAX - (uint64_t)sizeof(genann)) / (uint64_t)sizeof(double)) {
        return 0;
    }

    const int total_weights = (int)total_weights_u64;
    const int total_neurons = (int)total_neurons_u64;

    /* Allocate extra size for weights, outputs, and deltas. */
    const size_t size = sizeof(genann) + sizeof(double) * (size_t)total_doubles_u64;
    genann *ret = malloc(size);
    if (!ret) return 0;

    ret->inputs = inputs;
    ret->hidden_layers = hidden_layers;
    ret->hidden = hidden;
    ret->outputs = outputs;

    ret->total_weights = total_weights;
    ret->total_neurons = total_neurons;

    /* Set pointers. */
    ret->weight = (double*)((char*)ret + sizeof(genann));
    ret->output = ret->weight + ret->total_weights;
    ret->delta = ret->output + ret->total_neurons;

    ret->activation_hidden = genann_act_sigmoid_cached;
    ret->activation_output = genann_act_sigmoid_cached;

    return ret;
}


genann *genann_init(int inputs, int hidden_layers, int hidden, int outputs) {
    genann *ret = genann_alloc_uninitialized(inputs, hidden_layers, hidden, outputs);
    if (!ret) return 0;
    genann_randomize(ret);
    return ret;
}


static int genann_is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

static int genann_read_next_int(const char **cursor, int *out_val) {
    const char *p = *cursor;
    while (genann_is_ws(*p)) ++p;
    if (*p == '\0') return 0;
    errno = 0;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (errno != 0 || end == p || v < (long)INT_MIN || v > (long)INT_MAX) return 0;
    if (*end != '\0' && !genann_is_ws(*end)) return 0;
    *out_val = (int)v;
    *cursor = end;
    return 1;
}

static int genann_read_next_double(const char **cursor, double *out_val) {
    const char *p = *cursor;
    while (genann_is_ws(*p)) ++p;
    if (*p == '\0') return 0;

    int neg = 0;
    if (*p == '-') { neg = 1; ++p; }
    else if (*p == '+') { ++p; }

    const int64_t kMaxExp10 = 1000000000LL;
    uint64_t mant = 0;
    int sig_digits = 0;
    int any_digits = 0;
    int64_t exp10 = 0;

    while (*p >= '0' && *p <= '9') {
        any_digits = 1;
        int d = *p - '0';
        if (mant != 0 || d != 0) {
            if (sig_digits < 18) {
                mant = mant * 10u + (uint64_t)d;
                ++sig_digits;
            } else if (exp10 < kMaxExp10) {
                ++exp10;
            }
        }
        ++p;
    }
    if (*p == '.') {
        ++p;
        while (*p >= '0' && *p <= '9') {
            any_digits = 1;
            const int d = *p - '0';
            if (sig_digits < 18) {
                if (mant != 0 || d != 0) {
                    mant = mant * 10u + (uint64_t)d;
                    ++sig_digits;
                }
                if (exp10 > -kMaxExp10) {
                    --exp10;
                }
            }
            ++p;
        }
    }
    if (!any_digits) return 0;

    if (*p == 'e' || *p == 'E') {
        const char *ep = p + 1;
        int exp_neg = 0;
        if (*ep == '-') { exp_neg = 1; ++ep; }
        else if (*ep == '+') { ++ep; }
        int exp_digits = 0;
        int64_t parsed_exp = 0;
        while (*ep >= '0' && *ep <= '9') {
            exp_digits = 1;
            const int64_t digit = (int64_t)(*ep - '0');
            if (parsed_exp > (kMaxExp10 - digit) / 10) {
                parsed_exp = kMaxExp10;
            } else {
                parsed_exp = parsed_exp * 10 + digit;
            }
            ++ep;
        }
        if (!exp_digits) return 0;
        const int64_t delta = exp_neg ? -parsed_exp : parsed_exp;
        if (delta > 0 && exp10 > kMaxExp10 - delta) exp10 = kMaxExp10;
        else if (delta < 0 && exp10 < -kMaxExp10 - delta) exp10 = -kMaxExp10;
        else exp10 += delta;
        p = ep;
    }
    if (*p != '\0' && !genann_is_ws(*p)) return 0;

    double val = (double)mant;
    if (val != 0.0 && exp10 != 0) {
        if (exp10 < -340) {
            val = 0.0;
        } else if (exp10 < -300) {
            val *= pow(10.0, -300.0);
            val *= pow(10.0, (double)(exp10 + 300));
        } else if (exp10 > 320) {
            return 0;
        } else if (exp10 > 300) {
            val *= pow(10.0, 300.0);
            val *= pow(10.0, (double)(exp10 - 300));
        } else {
            val *= pow(10.0, (double)exp10);
        }
    }
    if (!isfinite(val)) return 0;
    *out_val = neg ? -val : val;
    *cursor = p;
    return 1;
}

genann *genann_read(char *in) {
    if (!in) return 0;
    const char *cursor = in;
    int inputs = 0, hidden_layers = 0, hidden = 0, outputs = 0;

    if (!genann_read_next_int(&cursor, &inputs)
     || !genann_read_next_int(&cursor, &hidden_layers)
     || !genann_read_next_int(&cursor, &hidden)
     || !genann_read_next_int(&cursor, &outputs)) {
        return 0;
    }

    genann *ann = genann_alloc_uninitialized(inputs, hidden_layers, hidden, outputs);
    if (!ann) return 0;

    for (int i = 0; i < ann->total_weights; ++i)
    {
        if (!genann_read_next_double(&cursor, &ann->weight[i])) {
            genann_free(ann);
            return 0;
        }
    }
    while (genann_is_ws(*cursor)) ++cursor;
    if (*cursor != '\0') {
        genann_free(ann);
        return 0;
    }

    return ann;
}


genann *genann_copy(genann const *ann) {
    const int size = sizeof(genann) + sizeof(double) * (ann->total_weights + ann->total_neurons + (ann->total_neurons - ann->inputs));
    genann *ret = malloc(size);
    if (!ret) return 0;

    memcpy(ret, ann, size);

    /* Set pointers. */
    ret->weight = (double*)((char*)ret + sizeof(genann));
    ret->output = ret->weight + ret->total_weights;
    ret->delta = ret->output + ret->total_neurons;

    return ret;
}


void genann_randomize(genann *ann) {
    int i;
    for (i = 0; i < ann->total_weights; ++i) {
        double r = GENANN_RANDOM();
        /* Sets weights from -0.5 to 0.5. */
        ann->weight[i] = r - 0.5;
    }
}


void genann_free(genann *ann) {
    /* The weight, output, and delta pointers go to the same buffer. */
    free(ann);
}


double const *genann_run(genann const *ann, double const *inputs) {
    double const *w = ann->weight;
    double *o = ann->output + ann->inputs;
    double const *i = ann->output;

    /* Copy the inputs to the scratch area, where we also store each neuron's
     * output, for consistency. This way the first layer isn't a special case. */
    memcpy(ann->output, inputs, sizeof(double) * ann->inputs);

    int h, j, k;

    const genann_actfun act = ann->activation_hidden;
    const genann_actfun acto = ann->activation_output;

    /* Figure hidden layers, if any. */
    for (h = 0; h < ann->hidden_layers; ++h) {
        for (j = 0; j < ann->hidden; ++j) {
            double sum = *w++ * -1.0;
            for (k = 0; k < (h == 0 ? ann->inputs : ann->hidden); ++k) {
                sum += *w++ * i[k];
            }
            *o++ = act(sum);
        }


        i += (h == 0 ? ann->inputs : ann->hidden);
    }

    double const *ret = o;

    /* Figure output layer. */
    for (j = 0; j < ann->outputs; ++j) {
        double sum = *w++ * -1.0;
        for (k = 0; k < (ann->hidden_layers ? ann->hidden : ann->inputs); ++k) {
            sum += *w++ * i[k];
        }
        *o++ = acto(sum);
    }

    /* Sanity check that we used all weights and wrote all outputs. */
    assert(w - ann->weight == ann->total_weights);
    assert(o - ann->output == ann->total_neurons);

    return ret;
}


void genann_train(genann const *ann, double const *inputs, double const *desired_outputs, double learning_rate) {
    /* To begin with, we must run the network forward. */
    genann_run(ann, inputs);

    int h, j, k;

    /* First set the output layer deltas. */
    {
        double const *o = ann->output + ann->inputs + ann->hidden * ann->hidden_layers; /* First output. */
        double *d = ann->delta + ann->hidden * ann->hidden_layers; /* First delta. */
        double const *t = desired_outputs; /* First desired output. */


        /* Set output layer deltas. */
        if (ann->activation_output == genann_act_linear) {
            for (j = 0; j < ann->outputs; ++j) {
                *d++ = *t++ - *o++;
            }
        } else {
            for (j = 0; j < ann->outputs; ++j) {
                *d++ = (*t - *o) * *o * (1.0 - *o);
                ++o; ++t;
            }
        }
    }


    /* Set hidden layer deltas, start on last layer and work backwards. */
    /* Note that loop is skipped in the case of hidden_layers == 0. */
    for (h = ann->hidden_layers - 1; h >= 0; --h) {

        /* Find first output and delta in this layer. */
        double const *o = ann->output + ann->inputs + (h * ann->hidden);
        double *d = ann->delta + (h * ann->hidden);

        /* Find first delta in following layer (which may be hidden or output). */
        double const * const dd = ann->delta + ((h+1) * ann->hidden);

        /* Find first weight in following layer (which may be hidden or output). */
        double const * const ww = ann->weight + ((ann->inputs+1) * ann->hidden) + ((ann->hidden+1) * ann->hidden * (h));

        for (j = 0; j < ann->hidden; ++j) {

            double delta = 0;

            for (k = 0; k < (h == ann->hidden_layers-1 ? ann->outputs : ann->hidden); ++k) {
                const double forward_delta = dd[k];
                const int windex = k * (ann->hidden + 1) + (j + 1);
                const double forward_weight = ww[windex];
                delta += forward_delta * forward_weight;
            }

            *d = *o * (1.0-*o) * delta;
            ++d; ++o;
        }
    }


    /* Train the outputs. */
    {
        /* Find first output delta. */
        double const *d = ann->delta + ann->hidden * ann->hidden_layers; /* First output delta. */

        /* Find first weight to first output delta. */
        double *w = ann->weight + (ann->hidden_layers
                ? ((ann->inputs+1) * ann->hidden + (ann->hidden+1) * ann->hidden * (ann->hidden_layers-1))
                : (0));

        /* Find first output in previous layer. */
        double const * const i = ann->output + (ann->hidden_layers
                ? (ann->inputs + (ann->hidden) * (ann->hidden_layers-1))
                : 0);

        /* Set output layer weights. */
        for (j = 0; j < ann->outputs; ++j) {
            for (k = 0; k < (ann->hidden_layers ? ann->hidden : ann->inputs) + 1; ++k) {
                if (k == 0) {
                    *w++ += *d * learning_rate * -1.0;
                } else {
                    *w++ += *d * learning_rate * i[k-1];
                }
            }

            ++d;
        }

        assert(w - ann->weight == ann->total_weights);
    }


    /* Train the hidden layers. */
    for (h = ann->hidden_layers - 1; h >= 0; --h) {

        /* Find first delta in this layer. */
        double const *d = ann->delta + (h * ann->hidden);

        /* Find first input to this layer. */
        double const *i = ann->output + (h
                ? (ann->inputs + ann->hidden * (h-1))
                : 0);

        /* Find first weight to this layer. */
        double *w = ann->weight + (h
                ? ((ann->inputs+1) * ann->hidden + (ann->hidden+1) * (ann->hidden) * (h-1))
                : 0);


        for (j = 0; j < ann->hidden; ++j) {
            for (k = 0; k < (h == 0 ? ann->inputs : ann->hidden) + 1; ++k) {
                if (k == 0) {
                    *w++ += *d * learning_rate * -1.0;
                } else {
                    *w++ += *d * learning_rate * i[k-1];
                }
            }
            ++d;
        }

    }

}


void genann_write(genann const *ann, FILE *out) {
    fprintf(out, "%d %d %d %d", ann->inputs, ann->hidden_layers, ann->hidden, ann->outputs);

    int i;
    for (i = 0; i < ann->total_weights; ++i) {
        fprintf(out, " %.20e", ann->weight[i]);
    }
}


