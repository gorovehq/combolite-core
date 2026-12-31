/* CMBQL Text Language Parser & Compiler (Spec 11.1, 11.11).
 *
 * Implements recursive-descent compilation of declarative SQL and pipeline Flux
 * queries into binary CMBQ operator trees, and stored procedures into CMBP bytecode.
 */
#include "cdb_compiler.h"
#include "cdb_lexer.h"
#include "cdb_query.h"
#include "cdb_proc.h"
#include "cdb_math.h"
#include "combolite/cdb_value.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_AST_NODES 128
#define MAX_AST_EXPRS 512
/* Maximum byte length of a field path/identifier. A path that would exceed
 * this is a fail-closed compile error (CDB_E_OVERFLOW), never a silently
 * truncated path that selects the wrong field (#36 FR3). */
#define CDB_QUERY_MAX_PATH 255u
#define MAX_OUTPUTS 32
#define MAX_KEYS 16
#define MAX_STRING_POOL 8192
#define MAX_VARS 64

/* Maximum CMBQL parser recursion depth (CWE-674, F2 / GHSA-rf29-8939-p85v).
 *
 * The recursive-descent query parser has two mutually-recursive cycles reachable
 * from untrusted query text: the expression cycle
 * (parse_expr -> ... -> parse_unary/parse_primary, re-entering parse_expr on a
 * parenthesised sub-expression, a function argument, or a NOT/MINUS unary) and
 * the query/source cycle (parse_query -> parse_source, re-entering parse_query on
 * a parenthesised subquery). A bare '(' allocates no AST node, so without this cap
 * nesting depth is bounded only by input length and tens of thousands of nested
 * '(' overflow the C call stack (SIGSEGV).
 *
 * 64 is far above any realistic legitimate nesting (the value decoder caps at
 * CDB_VALUE_MAX_DEPTH=32; hand-written queries rarely exceed single digits) yet
 * orders of magnitude below the frame budget of a default 8 MiB stack, so valid
 * queries compile unchanged while deep-nested abuse input fails closed with
 * CDB_E_DEPTH. A single shared counter bounds both recursion cycles. */
#define CDB_CMBQL_MAX_DEPTH 64

typedef struct ast_expr ast_expr;
typedef struct ast_node ast_node;

struct ast_expr {
    uint8_t tag; /* CDB_QUERY_EXPR_* */
    union {
        struct {
            uint8_t bytes[64];
            size_t len;
        } literal;
        struct {
            const char *path;
            size_t len;
        } field;
        struct {
            uint32_t index;
            const char *name;
            size_t name_len;
        } param;
        struct {
            uint8_t op;
            ast_expr *child;
        } unary;
        struct {
            uint8_t op;
            ast_expr *left;
            ast_expr *right;
        } binary;
        struct {
            uint16_t fn_id;
            uint16_t n_args;
            ast_expr *args[8];
        } call;
    } as;
};

typedef struct project_item {
    const char *alias;
    size_t alias_len;
    ast_expr *expr;
} project_item;

typedef struct sort_key_item {
    ast_expr *expr;
    uint8_t dir;
    uint8_t nulls;
} sort_key_item;

typedef struct agg_item {
    const char *alias;
    size_t alias_len;
    uint8_t fn;
    ast_expr *expr;
} agg_item;

struct ast_node {
    uint8_t tag; /* CDB_QUERY_NODE_* */
    union {
        struct {
            const char *store_name;
            size_t len;
        } scan;
        struct {
            const char *store_name;
            size_t store_len;
            uint64_t series;
            int64_t from_ts;
            int64_t to_ts;
        } timeseries;
        struct {
            ast_node *input;
            ast_expr *cond;
        } filter;
        struct {
            ast_node *input;
            int passthrough;
            size_t n_outputs;
            project_item outputs[MAX_OUTPUTS];
        } project;
        struct {
            ast_node *left;
            ast_node *right;
            uint8_t kind;
            ast_expr *cond;
        } join;
        struct {
            ast_node *input;
            size_t n_keys;
            sort_key_item keys[MAX_KEYS];
        } sort;
        struct {
            ast_node *input;
            uint64_t count;
            uint64_t offset;
        } limit;
        struct {
            ast_node *input;
            size_t n_groups;
            ast_expr *groups[MAX_OUTPUTS];
            size_t n_aggs;
            agg_item aggs[MAX_OUTPUTS];
        } aggregate;
        struct {
            ast_node *input;
            uint8_t type;
            const char *time_field;
            size_t time_field_len;
            uint64_t size_ns;
            uint64_t step_ns;
        } window;
        struct {
            ast_node *left;
            ast_node *right;
            uint8_t kind;
            uint64_t tolerance_ns;
            ast_expr *left_time;
            ast_expr *right_time;
            ast_expr *match_cond;
        } asof_join;
        struct {
            ast_node *input;
            const char *link_type;
            size_t link_len;
            uint8_t dir;
            uint64_t min_hops;
            uint64_t max_hops;
        } traverse;
        struct {
            ast_node *input;
            uint8_t mode;
            uint64_t limit;
            const char *query;
            size_t query_len;
            size_t n_fields;
            const char *fields[MAX_KEYS];
            size_t field_lens[MAX_KEYS];
        } text_search;
        struct {
            ast_node *input;
            const char *field;
            size_t field_len;
            ast_expr *near_expr;
            uint64_t k;
            uint8_t metric;
        } vector_search;
        struct {
            uint8_t fuse;
            size_t n_branches;
            ast_node *branches[MAX_KEYS];
            uint32_t weights[MAX_KEYS];
        } hybrid_rank;
        /* UNION (#35): the executor/wire already support UNION (0x07); only the
         * AST lacked a home for its branch list. Additive, compiler-internal. */
        struct {
            size_t n_branches;
            ast_node *branches[MAX_KEYS];
        } union_node;
        struct {
            ast_node *input;
            ast_expr *array_expr;
            const char *item_alias;
            size_t item_len;
            const char *idx_alias;
            size_t idx_len;
        } unnest;
    } as;
};

typedef struct compiler_ctx {
    cdb_lexer lex;
    cdb_catalog *cat;
    cdb_compile_error *err;

    ast_expr exprs[MAX_AST_EXPRS];
    size_t n_exprs;

    ast_node nodes[MAX_AST_NODES];
    size_t n_nodes;

    char str_pool[MAX_STRING_POOL];
    size_t str_pos;

    /* Current active store name for field qualification */
    const char *active_store;
    size_t active_store_len;

    /* Recursion-depth mediation (CWE-674, F2). depth is incremented across each
     * recursive parse edge and restored on return; depth_exceeded is a sticky
     * flag letting cdb_compile_query map the failure to CDB_E_DEPTH. */
    size_t depth;
    int depth_exceeded;

    /* Sticky flag: a field path/identifier exceeded CDB_QUERY_MAX_PATH. Lets
     * cdb_compile_query map the failure to CDB_E_OVERFLOW instead of silently
     * truncating the path (#36 FR3). */
    int path_overflow;
} compiler_ctx;

static void set_error(compiler_ctx *ctx, const cdb_token *tok, const char *msg)
{
    if (!ctx->err)
        return;
    ctx->err->line = tok ? tok->line : ctx->lex.line;
    ctx->err->col = tok ? tok->col : ctx->lex.col;
    snprintf(ctx->err->msg, sizeof(ctx->err->msg), "%s", msg);
}

/* Attempt to descend one recursion level. Returns 1 and increments depth when
 * within the cap; on over-depth records a bounded error, sets the sticky flag,
 * and returns 0 so the caller fails closed (returns NULL) without recursing.
 * Pairs with depth_leave at each recursive call site (symmetric, leak-free). */
static int depth_enter(compiler_ctx *ctx)
{
    if (ctx->depth >= (size_t)CDB_CMBQL_MAX_DEPTH) {
        ctx->depth_exceeded = 1;
        set_error(ctx, NULL, "query nesting exceeds maximum depth");
        return 0;
    }
    ctx->depth++;
    return 1;
}

/* Restore one recursion level. Call on every return path after depth_enter. */
static void depth_leave(compiler_ctx *ctx)
{
    ctx->depth--;
}

static const char *pool_strdup(compiler_ctx *ctx, const char *s, size_t len)
{
    if (ctx->str_pos + len + 1 >= MAX_STRING_POOL)
        return NULL;
    char *p = &ctx->str_pool[ctx->str_pos];
    memcpy(p, s, len);
    p[len] = '\0';
    ctx->str_pos += len + 1;
    return p;
}

static ast_expr *alloc_expr(compiler_ctx *ctx)
{
    if (ctx->n_exprs >= MAX_AST_EXPRS)
        return NULL;
    ast_expr *e = &ctx->exprs[ctx->n_exprs++];
    memset(e, 0, sizeof(*e));
    return e;
}

static ast_node *alloc_node(compiler_ctx *ctx)
{
    if (ctx->n_nodes >= MAX_AST_NODES)
        return NULL;
    ast_node *n = &ctx->nodes[ctx->n_nodes++];
    memset(n, 0, sizeof(*n));
    return n;
}

static int match(compiler_ctx *ctx, cdb_token_kind kind, cdb_token *out_tok)
{
    cdb_token tok;
    if (cdb_lexer_peek(&ctx->lex, &tok) != CDB_OK)
        return 0;
    if (tok.kind == kind) {
        cdb_lexer_next(&ctx->lex, &tok);
        if (out_tok)
            *out_tok = tok;
        return 1;
    }
    return 0;
}

static cdb_status expect(compiler_ctx *ctx, cdb_token_kind kind, const char *msg,
                         cdb_token *out_tok)
{
    cdb_token tok;
    cdb_status s = cdb_lexer_next(&ctx->lex, &tok);
    if (s != CDB_OK) {
        set_error(ctx, NULL, "Unexpected end of input");
        return s;
    }
    if (tok.kind != kind) {
        set_error(ctx, &tok, msg);
        return CDB_E_INVALID_ARG;
    }
    if (out_tok)
        *out_tok = tok;
    return CDB_OK;
}

static size_t encode_int_val(int64_t val, uint8_t *buf, size_t cap)
{
    cdb_value_writer vw;
    cdb_value_writer_init(&vw, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    if (cdb_value_write_int(&vw, val) != CDB_OK)
        return 0;
    return cdb_value_writer_len(&vw);
}

static size_t encode_f64_val(double val, uint8_t *buf, size_t cap)
{
    cdb_value_writer vw;
    cdb_value_writer_init(&vw, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    if (cdb_value_write_f64(&vw, val) != CDB_OK)
        return 0;
    return cdb_value_writer_len(&vw);
}

static size_t encode_bool_val(int val, uint8_t *buf, size_t cap)
{
    cdb_value_writer vw;
    cdb_value_writer_init(&vw, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    if (cdb_value_write_bool(&vw, val) != CDB_OK)
        return 0;
    return cdb_value_writer_len(&vw);
}

static size_t encode_null_val(uint8_t *buf, size_t cap)
{
    cdb_value_writer vw;
    cdb_value_writer_init(&vw, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    if (cdb_value_write_null(&vw) != CDB_OK)
        return 0;
    return cdb_value_writer_len(&vw);
}

static size_t encode_string_val(const char *s, size_t len, uint8_t *buf, size_t cap)
{
    cdb_value_writer vw;
    cdb_value_writer_init(&vw, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    if (cdb_value_write_string(&vw, s, len) != CDB_OK)
        return 0;
    return cdb_value_writer_len(&vw);
}

/* Forward declarations */
static ast_expr *parse_expr(compiler_ctx *ctx);
static ast_node *parse_source(compiler_ctx *ctx);
static ast_node *parse_query(compiler_ctx *ctx);
static int kw_is_field_name(cdb_token_kind k); /* #35 FR-A3 */

/* Maps standard function names to math call IDs (Spec 14.19.4) */
static uint16_t lookup_function_id(const char *name, size_t len)
{
#define MATCH_FN(str, id)                                  \
    if (len == strlen(str) && memcmp(name, str, len) == 0) \
    return id
    MATCH_FN("sin", CDB_FN_SIN);
    MATCH_FN("cos", CDB_FN_COS);
    MATCH_FN("tan", CDB_FN_TAN);
    MATCH_FN("asin", CDB_FN_ASIN);
    MATCH_FN("acos", CDB_FN_ACOS);
    MATCH_FN("atan", CDB_FN_ATAN);
    MATCH_FN("atan2", CDB_FN_ATAN2);
    MATCH_FN("sinh", CDB_FN_SINH);
    MATCH_FN("cosh", CDB_FN_COSH);
    MATCH_FN("tanh", CDB_FN_TANH);
    MATCH_FN("degrees", CDB_FN_DEGREES);
    MATCH_FN("radians", CDB_FN_RADIANS);
    MATCH_FN("exp", CDB_FN_EXP);
    MATCH_FN("log", CDB_FN_LN);
    MATCH_FN("ln", CDB_FN_LN);
    MATCH_FN("log10", CDB_FN_LOG10);
    MATCH_FN("log2", CDB_FN_LOG2);
    MATCH_FN("pow", CDB_FN_POW);
    MATCH_FN("sqrt", CDB_FN_SQRT);
    MATCH_FN("cbrt", CDB_FN_CBRT);
    MATCH_FN("hypot", CDB_FN_HYPOT);
    MATCH_FN("abs", CDB_FN_ABS);
    MATCH_FN("ceil", CDB_FN_CEIL);
    MATCH_FN("floor", CDB_FN_FLOOR);
    MATCH_FN("round", CDB_FN_ROUND);
    MATCH_FN("erf", CDB_FN_ERF);

    /* Geodesics & Navigation */
    MATCH_FN("distance_haversine", CDB_FN_HAVERSINE);
    MATCH_FN("haversine", CDB_FN_HAVERSINE);
    MATCH_FN("bearing", CDB_FN_BEARING);
    MATCH_FN("destination", CDB_FN_DESTINATION_LAT);
    MATCH_FN("cross_track_distance", CDB_FN_CROSS_TRACK_DISTANCE);

    /* SDR & DSP */
    MATCH_FN("fft_magnitude", CDB_FN_FFT_MAGNITUDE);
    MATCH_FN("fft_power", CDB_FN_FFT_POWER);
    MATCH_FN("rfft", CDB_FN_RFFT);
    MATCH_FN("ifft", CDB_FN_IFFT);
    MATCH_FN("iq_magnitude", CDB_FN_IQ_MAGNITUDE);
    MATCH_FN("iq_phase", CDB_FN_IQ_PHASE);
    MATCH_FN("iq_demod_fm", CDB_FN_IQ_DEMOD_FM);
    MATCH_FN("dbfs", CDB_FN_DBFS);
    MATCH_FN("fir_filter", CDB_FN_FIR_FILTER);

    /* Astronomy */
    MATCH_FN("astro_alt", CDB_FN_ASTRO_ALT);
    MATCH_FN("astro_az", CDB_FN_ASTRO_AZ);
    MATCH_FN("astro_range", CDB_FN_ASTRO_RANGE);
    MATCH_FN("astro_altaz_to_ra", CDB_FN_ASTRO_ALTAZ_TO_RA);
    MATCH_FN("astro_altaz_to_dec", CDB_FN_ASTRO_ALTAZ_TO_DEC);
    MATCH_FN("astro_radec_to_alt", CDB_FN_ASTRO_RADEC_TO_ALT);
    MATCH_FN("astro_radec_to_az", CDB_FN_ASTRO_RADEC_TO_AZ);
    MATCH_FN("astro_refraction", CDB_FN_ASTRO_REFRACTION);
    MATCH_FN("astro_angular_sep", CDB_FN_ASTRO_ANGULAR_SEP);

    /* Electronics */
    MATCH_FN("elec_thermistor_ntc", CDB_FN_ELEC_THERMISTOR_NTC);
    MATCH_FN("elec_steinhart_hart", CDB_FN_ELEC_STEINHART_HART);
    MATCH_FN("elec_adc_volts", CDB_FN_ELEC_ADC_VOLTS);
    MATCH_FN("elec_voltage_divider", CDB_FN_ELEC_VOLTAGE_DIVIDER);
    MATCH_FN("elec_parallel_r", CDB_FN_ELEC_PARALLEL_R);
    MATCH_FN("elec_dbm_to_watts", CDB_FN_ELEC_DBM_TO_WATTS);
    MATCH_FN("elec_watts_to_dbm", CDB_FN_ELEC_WATTS_TO_DBM);
    MATCH_FN("elec_rc_cutoff", CDB_FN_ELEC_RC_CUTOFF);
    MATCH_FN("elec_lc_resonance", CDB_FN_ELEC_LC_RESONANCE);
    MATCH_FN("elec_reactance_c", CDB_FN_ELEC_REACTANCE_C);
    MATCH_FN("elec_reactance_l", CDB_FN_ELEC_REACTANCE_L);

    /* Atmospheric & Fluid Dynamics */
    MATCH_FN("atmo_pressure_to_alt", CDB_FN_ATMO_PRESSURE_TO_ALT);
    MATCH_FN("atmo_alt_to_sealevel_p", CDB_FN_ATMO_ALT_TO_SEALEVEL_P);
    MATCH_FN("atmo_dew_point", CDB_FN_ATMO_DEW_POINT);
    MATCH_FN("atmo_vapor_pressure", CDB_FN_ATMO_VAPOR_PRESSURE);
    MATCH_FN("atmo_heat_index", CDB_FN_ATMO_HEAT_INDEX);
    MATCH_FN("fluid_reynolds", CDB_FN_FLUID_REYNOLDS);
    MATCH_FN("fluid_dynamic_pressure", CDB_FN_FLUID_DYNAMIC_PRESSURE);
    MATCH_FN("fluid_pitot_airspeed", CDB_FN_FLUID_PITOT_AIRSPEED);
    MATCH_FN("fluid_hydrostatic_pressure", CDB_FN_FLUID_HYDROSTATIC_PRESSURE);
    MATCH_FN("fluid_venturi_flow", CDB_FN_FLUID_VENTURI_FLOW);
#undef MATCH_FN

    return 0;
}

/* Records a fail-closed over-length path error and returns NULL so the caller
 * stops without emitting a truncated path (#36 FR3). */
static ast_expr *field_path_overflow(compiler_ctx *ctx, const cdb_token *tok)
{
    ctx->path_overflow = 1;
    set_error(ctx, tok, "field path exceeds 255 bytes");
    return NULL;
}

/* Automated 4-tier dotted path resolution (Spec 11.11.2) */
static ast_expr *resolve_field_identifier(compiler_ctx *ctx, const cdb_token *tok)
{
    ast_expr *e = alloc_expr(ctx);
    if (!e)
        return NULL;
    e->tag = CDB_QUERY_EXPR_FIELD;

    /* Tier 1: Quoted identifier. A backtick-quoted identifier preserves its
     * exact bytes, including any literal dot (no 0x1F substitution). The
     * oversized buffer lets an over-255 path be detected and rejected rather
     * than silently truncated (#36 FR3). */
    if (tok->is_quoted) {
        char buf[2 * CDB_QUERY_MAX_PATH + 2];
        size_t len = 0;
        cdb_token_unescape_string(tok, buf, sizeof(buf), &len);
        if (len > CDB_QUERY_MAX_PATH)
            return field_path_overflow(ctx, tok);
        e->as.field.path = pool_strdup(ctx, buf, len);
        e->as.field.len = len;
        return e;
    }

    /* Unquoted identifier */
    const char *text = tok->start;
    size_t len = tok->len;

    /* Check if token has dots */
    int has_dot = 0;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] == '.') {
            has_dot = 1;
            break;
        }
    }

    if (!has_dot) {
        e->as.field.path = pool_strdup(ctx, text, len);
        e->as.field.len = len;
        return e;
    }

    /* Tier 2: Check schema catalog for exact literal match */
    if (ctx->cat != NULL && ctx->active_store != NULL) {
        uint64_t store_id = 0;
        int sfound = 0;
        if (cdb_catalog_find_store(ctx->cat, ctx->active_store, ctx->active_store_len, &store_id,
                                   &sfound)
                == CDB_OK
            && sfound) {
            uint64_t fid = 0;
            int found = 0;
            if (cdb_catalog_field_lookup(ctx->cat, store_id, text, len, &fid, &found) == CDB_OK
                && found) {
                /* Exact field match in catalog schema: preserve literal dot */
                e->as.field.path = pool_strdup(ctx, text, len);
                e->as.field.len = len;
                return e;
            }
        }
    }

    /* Tier 3: Check if prefix is active table/store */
    if (ctx->active_store != NULL && len > ctx->active_store_len + 1
        && memcmp(text, ctx->active_store, ctx->active_store_len) == 0
        && text[ctx->active_store_len] == '.') {
        /* Qualified field: strip store prefix */
        const char *sub = text + ctx->active_store_len + 1;
        size_t sub_len = len - (ctx->active_store_len + 1);
        e->as.field.path = pool_strdup(ctx, sub, sub_len);
        e->as.field.len = sub_len;
        return e;
    }

    /* Tier 4: Schemaless document fallback: replace dots with 0x1F Unit
     * Separator. Output length equals input length (each byte maps 1:1), so an
     * over-255 path is a fail-closed error rather than a silent truncation
     * that would select the wrong field (#36 FR3). */
    if (len > CDB_QUERY_MAX_PATH)
        return field_path_overflow(ctx, tok);
    char buf[CDB_QUERY_MAX_PATH + 1];
    size_t out_idx = 0;
    for (size_t i = 0; i < len && out_idx + 1 < sizeof(buf); ++i) {
        if (text[i] == '.') {
            buf[out_idx++] = CDB_QUERY_PATH_SEP; /* 0x1F */
        } else {
            buf[out_idx++] = text[i];
        }
    }
    buf[out_idx] = '\0';
    e->as.field.path = pool_strdup(ctx, buf, out_idx);
    e->as.field.len = out_idx;
    return e;
}

static ast_expr *parse_primary(compiler_ctx *ctx)
{
    cdb_token tok;
    if (cdb_lexer_next(&ctx->lex, &tok) != CDB_OK)
        return NULL;

    /* Integer literal */
    if (tok.kind == CDB_TOK_INT) {
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_LITERAL;
        size_t elen =
            encode_int_val(tok.num_val.i64, e->as.literal.bytes, sizeof(e->as.literal.bytes));
        e->as.literal.len = elen;
        return e;
    }

    /* Float literal */
    if (tok.kind == CDB_TOK_FLOAT) {
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_LITERAL;
        size_t elen =
            encode_f64_val(tok.num_val.f64, e->as.literal.bytes, sizeof(e->as.literal.bytes));
        e->as.literal.len = elen;
        return e;
    }

    /* Boolean literals */
    if (tok.kind == CDB_TOK_KW_TRUE || tok.kind == CDB_TOK_KW_FALSE) {
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_LITERAL;
        int bval = (tok.kind == CDB_TOK_KW_TRUE) ? 1 : 0;
        size_t elen = encode_bool_val(bval, e->as.literal.bytes, sizeof(e->as.literal.bytes));
        e->as.literal.len = elen;
        return e;
    }

    /* NULL literal */
    if (tok.kind == CDB_TOK_KW_NULL) {
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_LITERAL;
        size_t elen = encode_null_val(e->as.literal.bytes, sizeof(e->as.literal.bytes));
        e->as.literal.len = elen;
        return e;
    }

    /* Backtick-quoted identifier: a field reference that preserves a literal
     * dot in the field name, distinct from '…'/"…" string literals (#36 FR3).
     * Routes through the quoted-identifier (Tier 1) path. */
    if (tok.kind == CDB_TOK_STRING && tok.quote_char == '`') {
        return resolve_field_identifier(ctx, &tok);
    }

    /* String literal */
    if (tok.kind == CDB_TOK_STRING) {
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        char unesc[256];
        size_t ulen = 0;
        cdb_token_unescape_string(&tok, unesc, sizeof(unesc), &ulen);
        e->tag = CDB_QUERY_EXPR_LITERAL;
        size_t elen =
            encode_string_val(unesc, ulen, e->as.literal.bytes, sizeof(e->as.literal.bytes));
        e->as.literal.len = elen;
        return e;
    }

    /* Parameter: $param */
    if (tok.kind == CDB_TOK_PARAM) {
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_PARAM;
        const char *name = tok.start + 1; /* Skip '$' */
        size_t nlen = tok.len - 1;
        /* If all digits, treat as param index */
        int all_digits = 1;
        for (size_t i = 0; i < nlen; ++i) {
            if (name[i] < '0' || name[i] > '9') {
                all_digits = 0;
                break;
            }
        }
        if (all_digits && nlen > 0) {
            e->as.param.index = (uint32_t)strtoul(name, NULL, 10);
        } else {
            e->as.param.name = pool_strdup(ctx, name, nlen);
            e->as.param.name_len = nlen;
        }
        return e;
    }

    /* Explicit Field("name") */
    if (tok.kind == CDB_TOK_KW_FIELD) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after Field", NULL) != CDB_OK)
            return NULL;
        cdb_token str_tok;
        if (expect(ctx, CDB_TOK_STRING, "Expected string argument in Field(...)", &str_tok)
            != CDB_OK)
            return NULL;
        if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after Field(string)", NULL) != CDB_OK)
            return NULL;
        char buf[256];
        size_t len = 0;
        cdb_token_unescape_string(&str_tok, buf, sizeof(buf), &len);
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_FIELD;
        e->as.field.path = pool_strdup(ctx, buf, len);
        e->as.field.len = len;
        return e;
    }

    /* Parenthesized expression: ( expr ) */
    if (tok.kind == CDB_TOK_LPAREN) {
        if (!depth_enter(ctx))
            return NULL; /* bound recursion (CWE-674, F2) */
        ast_expr *e = parse_expr(ctx);
        depth_leave(ctx);
        if (!e)
            return NULL;
        if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' to close expression", NULL) != CDB_OK)
            return NULL;
        return e;
    }

    /* Identifier or function call */
    if (tok.kind == CDB_TOK_IDENT) {
        cdb_token next;
        if (cdb_lexer_peek(&ctx->lex, &next) == CDB_OK && next.kind == CDB_TOK_LPAREN) {
            /* Function call */
            cdb_lexer_next(&ctx->lex, &next); /* Consume '(' */
            uint16_t fn_id = lookup_function_id(tok.start, (size_t)tok.len);
            if (fn_id == 0) {
                set_error(ctx, &tok, "Unknown function call");
                return NULL;
            }
            ast_expr *e = alloc_expr(ctx);
            if (!e)
                return NULL;
            e->tag = CDB_QUERY_EXPR_CALL;
            e->as.call.fn_id = fn_id;
            e->as.call.n_args = 0;

            if (!match(ctx, CDB_TOK_RPAREN, NULL)) {
                do {
                    if (!depth_enter(ctx))
                        return NULL; /* bound recursion (CWE-674, F2) */
                    ast_expr *arg = parse_expr(ctx);
                    depth_leave(ctx);
                    if (!arg)
                        return NULL;
                    if (e->as.call.n_args < 8) {
                        e->as.call.args[e->as.call.n_args++] = arg;
                    }
                } while (match(ctx, CDB_TOK_COMMA, NULL));
                if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after arguments", NULL) != CDB_OK)
                    return NULL;
            }
            return e;
        }

        /* Check for dotted identifier: ident.ident */
        cdb_token dot;
        if (cdb_lexer_peek(&ctx->lex, &dot) == CDB_OK && dot.kind == CDB_TOK_DOT) {
            /* Assemble a dotted identifier into a single string. Over-255
             * total length is a fail-closed error, not a silent truncation
             * that would resolve the wrong field (#36 FR3). */
            char dpath[CDB_QUERY_MAX_PATH + 1];
            size_t dlen;
            if ((size_t)tok.len > CDB_QUERY_MAX_PATH)
                return field_path_overflow(ctx, &tok);
            dlen = (size_t)tok.len;
            memcpy(dpath, tok.start, dlen);
            while (match(ctx, CDB_TOK_DOT, NULL)) {
                cdb_token part;
                if (cdb_lexer_next(&ctx->lex, &part) != CDB_OK)
                    return NULL;
                if (dlen + 1 + (size_t)part.len > CDB_QUERY_MAX_PATH)
                    return field_path_overflow(ctx, &part);
                dpath[dlen++] = '.';
                memcpy(&dpath[dlen], part.start, (size_t)part.len);
                dlen += (size_t)part.len;
            }
            dpath[dlen] = '\0';
            cdb_token synthetic;
            memset(&synthetic, 0, sizeof(synthetic));
            synthetic.start = dpath;
            synthetic.len = (uint32_t)dlen;
            synthetic.kind = CDB_TOK_IDENT;
            return resolve_field_identifier(ctx, &synthetic);
        }

        /* Standard single field identifier */
        return resolve_field_identifier(ctx, &tok);
    }

    /* Contextual keyword used as a field name (#35 FR-A3), e.g. `time`, `data`,
     * `source`. Treated as a plain field reference in expression position. */
    if (kw_is_field_name(tok.kind)) {
        cdb_token synthetic;
        memset(&synthetic, 0, sizeof(synthetic));
        synthetic.start = tok.start;
        synthetic.len = tok.len;
        synthetic.kind = CDB_TOK_IDENT;
        return resolve_field_identifier(ctx, &synthetic);
    }

    set_error(ctx, &tok, "Unexpected token in expression");
    return NULL;
}

static ast_expr *parse_unary(compiler_ctx *ctx)
{
    if (match(ctx, CDB_TOK_KW_NOT, NULL) || match(ctx, CDB_TOK_BANG, NULL)) {
        if (!depth_enter(ctx))
            return NULL; /* bound recursion (CWE-674, F2) */
        ast_expr *child = parse_unary(ctx);
        depth_leave(ctx);
        if (!child)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_UNARY;
        e->as.unary.op = CDB_UNARY_NOT;
        e->as.unary.child = child;
        return e;
    }
    if (match(ctx, CDB_TOK_MINUS, NULL)) {
        if (!depth_enter(ctx))
            return NULL; /* bound recursion (CWE-674, F2) */
        ast_expr *child = parse_unary(ctx);
        depth_leave(ctx);
        if (!child)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_UNARY;
        e->as.unary.op = CDB_UNARY_NEG;
        e->as.unary.child = child;
        return e;
    }
    return parse_primary(ctx);
}

static ast_expr *parse_mul(compiler_ctx *ctx)
{
    ast_expr *left = parse_unary(ctx);
    if (!left)
        return NULL;
    while (1) {
        uint8_t op = 0;
        if (match(ctx, CDB_TOK_STAR, NULL))
            op = CDB_BIN_MUL;
        else if (match(ctx, CDB_TOK_SLASH, NULL))
            op = CDB_BIN_DIV;
        else if (match(ctx, CDB_TOK_PERCENT, NULL))
            op = CDB_BIN_MOD;
        else
            break;

        ast_expr *right = parse_unary(ctx);
        if (!right)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_BINARY;
        e->as.binary.op = op;
        e->as.binary.left = left;
        e->as.binary.right = right;
        left = e;
    }
    return left;
}

static ast_expr *parse_add(compiler_ctx *ctx)
{
    ast_expr *left = parse_mul(ctx);
    if (!left)
        return NULL;
    while (1) {
        uint8_t op = 0;
        if (match(ctx, CDB_TOK_PLUS, NULL))
            op = CDB_BIN_ADD;
        else if (match(ctx, CDB_TOK_MINUS, NULL))
            op = CDB_BIN_SUB;
        else
            break;

        ast_expr *right = parse_mul(ctx);
        if (!right)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_BINARY;
        e->as.binary.op = op;
        e->as.binary.left = left;
        e->as.binary.right = right;
        left = e;
    }
    return left;
}

static ast_expr *parse_cmp(compiler_ctx *ctx)
{
    ast_expr *left = parse_add(ctx);
    if (!left)
        return NULL;
    while (1) {
        uint8_t op = 0;
        if (match(ctx, CDB_TOK_EQ_EQ, NULL) || match(ctx, CDB_TOK_EQ, NULL))
            op = CDB_BIN_EQ;
        else if (match(ctx, CDB_TOK_NE, NULL))
            op = CDB_BIN_NE;
        else if (match(ctx, CDB_TOK_LT, NULL))
            op = CDB_BIN_LT;
        else if (match(ctx, CDB_TOK_LE, NULL))
            op = CDB_BIN_LE;
        else if (match(ctx, CDB_TOK_GT, NULL))
            op = CDB_BIN_GT;
        else if (match(ctx, CDB_TOK_GE, NULL))
            op = CDB_BIN_GE;
        else if (match(ctx, CDB_TOK_KW_LIKE, NULL))
            op = CDB_BIN_LIKE;
        else
            break;

        ast_expr *right = parse_add(ctx);
        if (!right)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_BINARY;
        e->as.binary.op = op;
        e->as.binary.left = left;
        e->as.binary.right = right;
        left = e;
    }
    return left;
}

static ast_expr *parse_and(compiler_ctx *ctx)
{
    ast_expr *left = parse_cmp(ctx);
    if (!left)
        return NULL;
    while (match(ctx, CDB_TOK_KW_AND, NULL)) {
        ast_expr *right = parse_cmp(ctx);
        if (!right)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_BINARY;
        e->as.binary.op = CDB_BIN_AND;
        e->as.binary.left = left;
        e->as.binary.right = right;
        left = e;
    }
    return left;
}

static ast_expr *parse_or(compiler_ctx *ctx)
{
    ast_expr *left = parse_and(ctx);
    if (!left)
        return NULL;
    while (match(ctx, CDB_TOK_KW_OR, NULL)) {
        ast_expr *right = parse_and(ctx);
        if (!right)
            return NULL;
        ast_expr *e = alloc_expr(ctx);
        if (!e)
            return NULL;
        e->tag = CDB_QUERY_EXPR_BINARY;
        e->as.binary.op = CDB_BIN_OR;
        e->as.binary.left = left;
        e->as.binary.right = right;
        left = e;
    }
    return left;
}

static ast_expr *parse_expr(compiler_ctx *ctx)
{
    return parse_or(ctx);
}

/* ------------------------------------------------------------------------- *
 * Sub-feature A (#35): CMBQL-TEXT grammar for the 8 previously text-unreachable
 * operators (AGGREGATE, UNION, TRAVERSE, TEXT_SEARCH, VECTOR_SEARCH,
 * HYBRID_RANK, ASOF_JOIN, UNNEST). These productions parse the pipeline/stream
 * surface syntax (spec 11.11.1/11.11.3) and populate the AST members the
 * existing serialize_node cases map onto the wire the executor already
 * consumes (ADR-1). All input is validated; malformed clauses fail closed with
 * a typed error (CDB_E_INVALID_ARG / CDB_E_DEPTH), never a partial/garbage plan
 * (FR-A4, CWE-20/-674). No executor/wire change.
 * ------------------------------------------------------------------------- */

/* Maps an aggregate function name to its wire opcode; 0 when not an aggregate
 * (so count/sum/avg/... are recognised in aggregate position without colliding
 * with the scalar math-function table). */
static uint8_t lookup_agg_fn(const char *name, size_t len)
{
#define MATCH_AGG(str, id)                                 \
    if (len == strlen(str) && memcmp(name, str, len) == 0) \
    return (uint8_t)(id)
    MATCH_AGG("count", CDB_AGG_COUNT);
    MATCH_AGG("sum", CDB_AGG_SUM);
    MATCH_AGG("avg", CDB_AGG_AVG);
    MATCH_AGG("mean", CDB_AGG_AVG);
    MATCH_AGG("min", CDB_AGG_MIN);
    MATCH_AGG("max", CDB_AGG_MAX);
    MATCH_AGG("first", CDB_AGG_FIRST);
    MATCH_AGG("last", CDB_AGG_LAST);
    MATCH_AGG("stddev", CDB_AGG_STDDEV);
    MATCH_AGG("variance", CDB_AGG_VARIANCE);
    MATCH_AGG("var", CDB_AGG_VARIANCE);
#undef MATCH_AGG
    return 0;
}

/* Contextual keywords permitted as a field/identifier in expression position
 * (FR-A3): tokens the lexer classifies as keywords but which are common field
 * names (time, data, source, ...). Structural keywords (SELECT, FROM, JOIN,
 * aggregate-function words, ...) are deliberately excluded. */
static int kw_is_field_name(cdb_token_kind k)
{
    switch (k) {
    case CDB_TOK_KW_TIME:
    case CDB_TOK_KW_DATA:
    case CDB_TOK_KW_SOURCE:
    case CDB_TOK_KW_SEARCH:
    case CDB_TOK_KW_WEIGHT:
    case CDB_TOK_KW_KEY:
    case CDB_TOK_KW_TYPE:
    case CDB_TOK_KW_STEP:
    case CDB_TOK_KW_AGE:
    case CDB_TOK_KW_TAGS:
    case CDB_TOK_KW_SERIES:
    case CDB_TOK_KW_MODEL:
    case CDB_TOK_KW_STORE:
    case CDB_TOK_KW_ACTION:
    case CDB_TOK_KW_SUMMARY:
    case CDB_TOK_KW_VALUES:
    case CDB_TOK_KW_ROLE:
    case CDB_TOK_KW_TENANT:
    case CDB_TOK_KW_SYNC: return 1;
    default: return 0;
    }
}

/* Builds a literal boolean expression (used as a safe default for an absent
 * optional match condition). */
static ast_expr *make_bool_literal(compiler_ctx *ctx, int val)
{
    ast_expr *e = alloc_expr(ctx);
    if (!e)
        return NULL;
    e->tag = CDB_QUERY_EXPR_LITERAL;
    e->as.literal.len = encode_bool_val(val, e->as.literal.bytes, sizeof(e->as.literal.bytes));
    return e;
}

/* Reads one value token as a pooled, unescaped string (accepts a string literal
 * or a bare identifier/keyword token). Returns NULL and records an error on
 * allocation/lex failure. */
static const char *parse_strval(compiler_ctx *ctx, size_t *out_len)
{
    cdb_token t;
    char buf[256];
    size_t len = 0;
    if (cdb_lexer_next(&ctx->lex, &t) != CDB_OK) {
        set_error(ctx, NULL, "Expected a value");
        return NULL;
    }
    if (t.kind == CDB_TOK_STRING || t.is_quoted) {
        cdb_token_unescape_string(&t, buf, sizeof(buf), &len);
    } else {
        len = (size_t)t.len < sizeof(buf) - 1 ? (size_t)t.len : sizeof(buf) - 1;
        memcpy(buf, t.start, len);
    }
    const char *p = pool_strdup(ctx, buf, len);
    if (!p) {
        set_error(ctx, &t, "String pool exhausted");
        return NULL;
    }
    if (out_len)
        *out_len = len;
    return p;
}

/* Reads a non-negative integer argument value. Returns 0 on success, -1 on
 * error (bounds/overflow fail closed; CWE-190). */
static int parse_uint_arg(compiler_ctx *ctx, uint64_t *out)
{
    cdb_token t;
    if (expect(ctx, CDB_TOK_INT, "Expected integer value", &t) != CDB_OK)
        return -1;
    if (t.num_val.i64 < 0) {
        set_error(ctx, &t, "Expected a non-negative integer");
        return -1;
    }
    *out = (uint64_t)t.num_val.i64;
    return 0;
}

static int parse_int_arg(compiler_ctx *ctx, int64_t *out)
{
    cdb_token t;
    if (expect(ctx, CDB_TOK_INT, "Expected integer value", &t) != CDB_OK)
        return -1;
    *out = t.num_val.i64;
    return 0;
}

/* Case-insensitive match of a pooled string against a C literal. */
static int strval_ci_eq(const char *s, size_t len, const char *lit)
{
    size_t ll = strlen(lit);
    if (len != ll)
        return 0;
    for (size_t i = 0; i < len; ++i) {
        char a = s[i];
        char b = lit[i];
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

/* Reads one "name:" argument key; returns the key token (ident or keyword) and
 * consumes the ':' separator. Returns 0 on success, -1 on error. */
static int parse_arg_key(compiler_ctx *ctx, cdb_token *key)
{
    if (cdb_lexer_next(&ctx->lex, key) != CDB_OK) {
        set_error(ctx, NULL, "Expected argument name");
        return -1;
    }
    if (key->kind == CDB_TOK_RPAREN) {
        set_error(ctx, key, "Missing argument before ')'");
        return -1;
    }
    if (expect(ctx, CDB_TOK_COLON, "Expected ':' after argument name", NULL) != CDB_OK)
        return -1;
    return 0;
}

static ast_node *parse_source(compiler_ctx *ctx);
static ast_node *parse_pipeline(compiler_ctx *ctx, ast_node *source);

/* Parses a branch sub-plan (used by HybridRank/Union): a source optionally
 * followed by pipeline stages. Recursion is depth-bounded (CWE-674). */
static ast_node *parse_branch(compiler_ctx *ctx)
{
    if (!depth_enter(ctx))
        return NULL;
    ast_node *src = parse_source(ctx);
    ast_node *res = src ? parse_pipeline(ctx, src) : NULL;
    depth_leave(ctx);
    return res;
}

/* Parses the NamedArgList of a text_search stage/constructor into node n
 * (already tagged TEXT_SEARCH with its input set). Consumes up to and including
 * the closing ')'. Requires a query; validates mode. */
static int parse_text_search_args(compiler_ctx *ctx, ast_node *n)
{
    int have_query = 0;
    n->as.text_search.mode = CDB_QUERY_FTS_ANY;
    n->as.text_search.limit = 0;
    n->as.text_search.n_fields = 0;
    n->as.text_search.query = "";
    n->as.text_search.query_len = 0;

    while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
        cdb_token key;
        if (parse_arg_key(ctx, &key) != 0)
            return -1;
        if (cdb_token_equals_ci(&key, "query")) {
            size_t ql = 0;
            const char *q = parse_strval(ctx, &ql);
            if (!q)
                return -1;
            n->as.text_search.query = q;
            n->as.text_search.query_len = ql;
            have_query = 1;
        } else if (cdb_token_equals_ci(&key, "mode")) {
            size_t ml = 0;
            const char *m = parse_strval(ctx, &ml);
            if (!m)
                return -1;
            if (strval_ci_eq(m, ml, "any"))
                n->as.text_search.mode = CDB_QUERY_FTS_ANY;
            else if (strval_ci_eq(m, ml, "all"))
                n->as.text_search.mode = CDB_QUERY_FTS_ALL;
            else {
                set_error(ctx, &key, "text_search mode must be 'any' or 'all'");
                return -1;
            }
        } else if (cdb_token_equals_ci(&key, "limit")) {
            if (parse_uint_arg(ctx, &n->as.text_search.limit) != 0)
                return -1;
        } else if (cdb_token_equals_ci(&key, "fields")) {
            if (expect(ctx, CDB_TOK_LBRACKET, "Expected '[' for fields list", NULL) != CDB_OK)
                return -1;
            if (!match(ctx, CDB_TOK_RBRACKET, NULL)) {
                do {
                    size_t fl = 0;
                    const char *f = parse_strval(ctx, &fl);
                    if (!f)
                        return -1;
                    if (n->as.text_search.n_fields >= MAX_KEYS) {
                        set_error(ctx, &key, "Too many text_search fields");
                        return -1;
                    }
                    size_t fi = n->as.text_search.n_fields++;
                    n->as.text_search.fields[fi] = f;
                    n->as.text_search.field_lens[fi] = fl;
                } while (match(ctx, CDB_TOK_COMMA, NULL));
                if (expect(ctx, CDB_TOK_RBRACKET, "Expected ']' after fields", NULL) != CDB_OK)
                    return -1;
            }
        } else if (cdb_token_equals_ci(&key, "field")) {
            size_t fl = 0;
            const char *f = parse_strval(ctx, &fl);
            if (!f)
                return -1;
            if (n->as.text_search.n_fields >= MAX_KEYS) {
                set_error(ctx, &key, "Too many text_search fields");
                return -1;
            }
            size_t fi = n->as.text_search.n_fields++;
            n->as.text_search.fields[fi] = f;
            n->as.text_search.field_lens[fi] = fl;
        } else {
            set_error(ctx, &key, "Unknown text_search argument");
            return -1;
        }
        match(ctx, CDB_TOK_COMMA, NULL);
    }
    if (!have_query) {
        set_error(ctx, NULL, "text_search requires a 'query' argument");
        return -1;
    }
    return 0;
}

/* Parses the NamedArgList of a vector_search stage/constructor into node n
 * (already tagged, input set). Requires field and near; validates metric. */
static int parse_vector_search_args(compiler_ctx *ctx, ast_node *n)
{
    int have_field = 0, have_near = 0;
    n->as.vector_search.field = "";
    n->as.vector_search.field_len = 0;
    n->as.vector_search.near_expr = NULL;
    n->as.vector_search.k = 0;
    n->as.vector_search.metric = CDB_QUERY_METRIC_DEFAULT;

    while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
        cdb_token key;
        if (parse_arg_key(ctx, &key) != 0)
            return -1;
        if (cdb_token_equals_ci(&key, "field")) {
            size_t fl = 0;
            const char *f = parse_strval(ctx, &fl);
            if (!f)
                return -1;
            n->as.vector_search.field = f;
            n->as.vector_search.field_len = fl;
            have_field = 1;
        } else if (cdb_token_equals_ci(&key, "near")) {
            ast_expr *e = parse_expr(ctx);
            if (!e)
                return -1;
            n->as.vector_search.near_expr = e;
            have_near = 1;
        } else if (cdb_token_equals_ci(&key, "k")) {
            if (parse_uint_arg(ctx, &n->as.vector_search.k) != 0)
                return -1;
        } else if (cdb_token_equals_ci(&key, "metric")) {
            size_t ml = 0;
            const char *m = parse_strval(ctx, &ml);
            if (!m)
                return -1;
            if (strval_ci_eq(m, ml, "default"))
                n->as.vector_search.metric = CDB_QUERY_METRIC_DEFAULT;
            else if (strval_ci_eq(m, ml, "euclidean") || strval_ci_eq(m, ml, "l2"))
                n->as.vector_search.metric = CDB_QUERY_METRIC_EUCLIDEAN;
            else if (strval_ci_eq(m, ml, "cosine"))
                n->as.vector_search.metric = CDB_QUERY_METRIC_COSINE;
            else if (strval_ci_eq(m, ml, "dot"))
                n->as.vector_search.metric = CDB_QUERY_METRIC_DOT;
            else {
                set_error(ctx, &key, "unknown vector_search metric");
                return -1;
            }
        } else {
            set_error(ctx, &key, "Unknown vector_search argument");
            return -1;
        }
        match(ctx, CDB_TOK_COMMA, NULL);
    }
    if (!have_field || !have_near) {
        set_error(ctx, NULL, "vector_search requires 'field' and 'near' arguments");
        return -1;
    }
    return 0;
}

/* Parses the NamedArgList of a traverse stage/constructor into node n (already
 * tagged, input set). Requires link; validates direction and hop bounds. */
static int parse_traverse_args(compiler_ctx *ctx, ast_node *n)
{
    int have_link = 0, have_max = 0;
    n->as.traverse.link_type = "";
    n->as.traverse.link_len = 0;
    n->as.traverse.dir = CDB_TRAVERSE_FWD;
    n->as.traverse.min_hops = 1;
    n->as.traverse.max_hops = 1;

    while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
        cdb_token key;
        if (parse_arg_key(ctx, &key) != 0)
            return -1;
        if (cdb_token_equals_ci(&key, "link") || cdb_token_equals_ci(&key, "type")) {
            size_t ll = 0;
            const char *l = parse_strval(ctx, &ll);
            if (!l)
                return -1;
            n->as.traverse.link_type = l;
            n->as.traverse.link_len = ll;
            have_link = 1;
        } else if (cdb_token_equals_ci(&key, "dir") || cdb_token_equals_ci(&key, "direction")) {
            size_t dl = 0;
            const char *d = parse_strval(ctx, &dl);
            if (!d)
                return -1;
            if (strval_ci_eq(d, dl, "fwd") || strval_ci_eq(d, dl, "forward")
                || strval_ci_eq(d, dl, "out"))
                n->as.traverse.dir = CDB_TRAVERSE_FWD;
            else if (strval_ci_eq(d, dl, "rev") || strval_ci_eq(d, dl, "reverse"))
                n->as.traverse.dir = CDB_TRAVERSE_REV;
            else if (strval_ci_eq(d, dl, "both"))
                n->as.traverse.dir = CDB_TRAVERSE_BOTH;
            else {
                set_error(ctx, &key, "traverse dir must be 'fwd', 'rev' or 'both'");
                return -1;
            }
        } else if (cdb_token_equals_ci(&key, "min")) {
            if (parse_uint_arg(ctx, &n->as.traverse.min_hops) != 0)
                return -1;
        } else if (cdb_token_equals_ci(&key, "max")) {
            if (parse_uint_arg(ctx, &n->as.traverse.max_hops) != 0)
                return -1;
            have_max = 1;
        } else {
            set_error(ctx, &key, "Unknown traverse argument");
            return -1;
        }
        match(ctx, CDB_TOK_COMMA, NULL);
    }
    if (!have_link) {
        set_error(ctx, NULL, "traverse requires a 'link' argument");
        return -1;
    }
    if (!have_max)
        n->as.traverse.max_hops = n->as.traverse.min_hops;
    if (n->as.traverse.max_hops < n->as.traverse.min_hops) {
        set_error(ctx, NULL, "traverse max hops below min hops");
        return -1;
    }
    return 0;
}

/* TimeSeries(store: "s", series: N[, from: T0][, to: T1]) -- the leaf points
 * source (db-combolite#206). store + series are required; from/to default to the
 * full range. */
static int parse_timeseries_args(compiler_ctx *ctx, ast_node *n)
{
    int have_store = 0, have_series = 0;
    n->as.timeseries.store_name = "";
    n->as.timeseries.store_len = 0;
    n->as.timeseries.series = 0;
    n->as.timeseries.from_ts = INT64_MIN;
    n->as.timeseries.to_ts = INT64_MAX;

    while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
        cdb_token key;
        if (parse_arg_key(ctx, &key) != 0)
            return -1;
        if (cdb_token_equals_ci(&key, "store")) {
            size_t sl = 0;
            const char *sname = parse_strval(ctx, &sl);
            if (!sname)
                return -1;
            n->as.timeseries.store_name = sname;
            n->as.timeseries.store_len = sl;
            have_store = 1;
        } else if (cdb_token_equals_ci(&key, "series")) {
            if (parse_uint_arg(ctx, &n->as.timeseries.series) != 0)
                return -1;
            have_series = 1;
        } else if (cdb_token_equals_ci(&key, "from")) {
            if (parse_int_arg(ctx, &n->as.timeseries.from_ts) != 0)
                return -1;
        } else if (cdb_token_equals_ci(&key, "to")) {
            if (parse_int_arg(ctx, &n->as.timeseries.to_ts) != 0)
                return -1;
        } else {
            set_error(ctx, &key, "Unknown TimeSeries argument");
            return -1;
        }
        match(ctx, CDB_TOK_COMMA, NULL);
    }
    if (!have_store) {
        set_error(ctx, NULL, "TimeSeries requires a 'store' argument");
        return -1;
    }
    if (!have_series) {
        set_error(ctx, NULL, "TimeSeries requires a 'series' argument");
        return -1;
    }
    if (n->as.timeseries.to_ts < n->as.timeseries.from_ts) {
        set_error(ctx, NULL, "TimeSeries 'to' below 'from'");
        return -1;
    }
    return 0;
}

/* Parses the NamedArgList of an asof_join stage/constructor into node n (already
 * tagged, left/right set). Requires left_time and right_time; validates kind. */
static int parse_asof_join_args(compiler_ctx *ctx, ast_node *n)
{
    int have_lt = 0, have_rt = 0;
    n->as.asof_join.kind = CDB_ASOF_BACKWARD;
    n->as.asof_join.tolerance_ns = 0;
    n->as.asof_join.left_time = NULL;
    n->as.asof_join.right_time = NULL;
    n->as.asof_join.match_cond = NULL;

    while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
        cdb_token key;
        if (parse_arg_key(ctx, &key) != 0)
            return -1;
        if (cdb_token_equals_ci(&key, "left_time")) {
            ast_expr *e = parse_expr(ctx);
            if (!e)
                return -1;
            n->as.asof_join.left_time = e;
            have_lt = 1;
        } else if (cdb_token_equals_ci(&key, "right_time")) {
            ast_expr *e = parse_expr(ctx);
            if (!e)
                return -1;
            n->as.asof_join.right_time = e;
            have_rt = 1;
        } else if (cdb_token_equals_ci(&key, "match")) {
            ast_expr *e = parse_expr(ctx);
            if (!e)
                return -1;
            n->as.asof_join.match_cond = e;
        } else if (cdb_token_equals_ci(&key, "kind")) {
            size_t kl = 0;
            const char *k = parse_strval(ctx, &kl);
            if (!k)
                return -1;
            if (strval_ci_eq(k, kl, "backward"))
                n->as.asof_join.kind = CDB_ASOF_BACKWARD;
            else if (strval_ci_eq(k, kl, "forward"))
                n->as.asof_join.kind = CDB_ASOF_FORWARD;
            else if (strval_ci_eq(k, kl, "nearest"))
                n->as.asof_join.kind = CDB_ASOF_NEAREST;
            else {
                set_error(ctx, &key, "asof_join kind must be backward/forward/nearest");
                return -1;
            }
        } else if (cdb_token_equals_ci(&key, "tolerance")) {
            if (parse_uint_arg(ctx, &n->as.asof_join.tolerance_ns) != 0)
                return -1;
        } else {
            set_error(ctx, &key, "Unknown asof_join argument");
            return -1;
        }
        match(ctx, CDB_TOK_COMMA, NULL);
    }
    if (!have_lt || !have_rt) {
        set_error(ctx, NULL, "asof_join requires 'left_time' and 'right_time'");
        return -1;
    }
    if (!n->as.asof_join.match_cond) {
        n->as.asof_join.match_cond = make_bool_literal(ctx, 1);
        if (!n->as.asof_join.match_cond)
            return -1;
    }
    return 0;
}

/* Parses a hybrid_rank NamedArgList into node n (tagged HYBRID_RANK). Branches
 * are sub-plans; weights optional (default 1000 each); fuse must be RRF. */
static int parse_hybrid_rank_args(compiler_ctx *ctx, ast_node *n)
{
    size_t n_weights = 0;
    uint32_t weights[MAX_KEYS];
    n->as.hybrid_rank.fuse = CDB_FUSE_RRF;
    n->as.hybrid_rank.n_branches = 0;

    while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
        cdb_token key;
        if (parse_arg_key(ctx, &key) != 0)
            return -1;
        if (cdb_token_equals_ci(&key, "branches")) {
            if (expect(ctx, CDB_TOK_LBRACKET, "Expected '[' for branches list", NULL) != CDB_OK)
                return -1;
            do {
                ast_node *b = parse_branch(ctx);
                if (!b)
                    return -1;
                if (n->as.hybrid_rank.n_branches >= MAX_KEYS) {
                    set_error(ctx, &key, "Too many hybrid_rank branches");
                    return -1;
                }
                n->as.hybrid_rank.branches[n->as.hybrid_rank.n_branches++] = b;
            } while (match(ctx, CDB_TOK_COMMA, NULL));
            if (expect(ctx, CDB_TOK_RBRACKET, "Expected ']' after branches", NULL) != CDB_OK)
                return -1;
        } else if (cdb_token_equals_ci(&key, "weights")) {
            if (expect(ctx, CDB_TOK_LBRACKET, "Expected '[' for weights list", NULL) != CDB_OK)
                return -1;
            do {
                uint64_t wv = 0;
                if (parse_uint_arg(ctx, &wv) != 0)
                    return -1;
                if (wv > 0xFFFFFFFFu) {
                    set_error(ctx, &key, "hybrid_rank weight out of range");
                    return -1;
                }
                if (n_weights >= MAX_KEYS) {
                    set_error(ctx, &key, "Too many hybrid_rank weights");
                    return -1;
                }
                weights[n_weights++] = (uint32_t)wv;
            } while (match(ctx, CDB_TOK_COMMA, NULL));
            if (expect(ctx, CDB_TOK_RBRACKET, "Expected ']' after weights", NULL) != CDB_OK)
                return -1;
        } else if (cdb_token_equals_ci(&key, "fuse")) {
            size_t fl = 0;
            const char *f = parse_strval(ctx, &fl);
            if (!f)
                return -1;
            if (!strval_ci_eq(f, fl, "rrf")) {
                set_error(ctx, &key, "hybrid_rank fuse must be 'rrf'");
                return -1;
            }
        } else {
            set_error(ctx, &key, "Unknown hybrid_rank argument");
            return -1;
        }
        match(ctx, CDB_TOK_COMMA, NULL);
    }
    if (n->as.hybrid_rank.n_branches == 0) {
        set_error(ctx, NULL, "hybrid_rank requires at least one branch");
        return -1;
    }
    if (n_weights != 0 && n_weights != n->as.hybrid_rank.n_branches) {
        set_error(ctx, NULL, "hybrid_rank weights count must match branches");
        return -1;
    }
    for (size_t i = 0; i < n->as.hybrid_rank.n_branches; ++i)
        n->as.hybrid_rank.weights[i] = (n_weights != 0) ? weights[i] : 1000u;
    return 0;
}

/* Parses the body of an aggregate output given its function token `fn_tok` and
 * an optional alias: `aggfn(expr|*)`, with an optional trailing `AS alias`. */
static int parse_agg_output_tail(compiler_ctx *ctx, ast_node *n, const cdb_token *fn_tok,
                                 const char *alias, size_t alias_len)
{
    uint8_t fn = lookup_agg_fn(fn_tok->start, (size_t)fn_tok->len);
    if (fn == 0) {
        set_error(ctx, fn_tok, "Expected aggregate function (count/sum/avg/min/max/...)");
        return -1;
    }
    if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after aggregate function", NULL) != CDB_OK)
        return -1;
    ast_expr *expr = NULL;
    if (match(ctx, CDB_TOK_STAR, NULL)) {
        /* count(*) (and any-fn(*)): a constant non-null expr makes COUNT count
         * every row (closes the BACKLOG 'count(*)' item). */
        expr = alloc_expr(ctx);
        if (!expr)
            return -1;
        expr->tag = CDB_QUERY_EXPR_LITERAL;
        expr->as.literal.len =
            encode_int_val(1, expr->as.literal.bytes, sizeof(expr->as.literal.bytes));
    } else {
        expr = parse_expr(ctx);
        if (!expr)
            return -1;
    }
    if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after aggregate argument", NULL) != CDB_OK)
        return -1;
    if (!alias) {
        if (match(ctx, CDB_TOK_KW_AS, NULL) || match(ctx, CDB_TOK_COLON, NULL)) {
            cdb_token atok;
            if (expect(ctx, CDB_TOK_IDENT, "Expected aggregate alias", &atok) != CDB_OK)
                return -1;
            alias = pool_strdup(ctx, atok.start, (size_t)atok.len);
            if (!alias)
                return -1;
            alias_len = (size_t)atok.len;
        } else {
            /* Default the alias to the function name. */
            alias = pool_strdup(ctx, fn_tok->start, (size_t)fn_tok->len);
            if (!alias)
                return -1;
            alias_len = (size_t)fn_tok->len;
        }
    }
    if (n->as.aggregate.n_aggs >= MAX_OUTPUTS) {
        set_error(ctx, fn_tok, "Too many aggregate outputs");
        return -1;
    }
    size_t ai = n->as.aggregate.n_aggs++;
    n->as.aggregate.aggs[ai].alias = alias;
    n->as.aggregate.aggs[ai].alias_len = alias_len;
    n->as.aggregate.aggs[ai].fn = fn;
    n->as.aggregate.aggs[ai].expr = expr;
    return 0;
}

/* Parses one aggregate output: `alias : aggfn(expr|*)` or `aggfn(expr|*) [AS alias]`. */
static int parse_agg_output(compiler_ctx *ctx, ast_node *n)
{
    cdb_token first;
    if (cdb_lexer_next(&ctx->lex, &first) != CDB_OK) {
        set_error(ctx, NULL, "Expected aggregate output");
        return -1;
    }
    /* Leading `alias :` form (spec 11.11.1 example: avg_v: avg(voltage)). An
     * IDENT followed by ':' is an alias; otherwise `first` is the function. */
    if (first.kind == CDB_TOK_IDENT) {
        cdb_token after;
        if (cdb_lexer_peek(&ctx->lex, &after) == CDB_OK && after.kind == CDB_TOK_COLON) {
            cdb_lexer_next(&ctx->lex, &after); /* consume ':' */
            const char *alias = pool_strdup(ctx, first.start, (size_t)first.len);
            if (!alias)
                return -1;
            size_t alias_len = (size_t)first.len;
            cdb_token fn_tok;
            if (cdb_lexer_next(&ctx->lex, &fn_tok) != CDB_OK) {
                set_error(ctx, NULL, "Expected aggregate function");
                return -1;
            }
            return parse_agg_output_tail(ctx, n, &fn_tok, alias, alias_len);
        }
    }
    return parse_agg_output_tail(ctx, n, &first, NULL, 0);
}
/* Parse stream sources: Scan("name"), operator constructors, or table names. */
static ast_node *parse_source(compiler_ctx *ctx)
{
    cdb_token tok;

    /* Stream-operator constructors (#35, spec 11.11.3 StreamOp). Checked before
     * the bare-identifier Scan fallback so e.g. Union(...) is not mistaken for a
     * store named "Union". */
    if (match(ctx, CDB_TOK_KW_TEXTSEARCH, &tok)) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after TextSearch", NULL) != CDB_OK)
            return NULL;
        ast_node *src = parse_source(ctx);
        if (!src)
            return NULL;
        if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after TextSearch source", NULL) != CDB_OK)
            return NULL;
        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_TEXT_SEARCH;
        n->as.text_search.input = src;
        if (parse_text_search_args(ctx, n) != 0)
            return NULL;
        return n;
    }
    if (match(ctx, CDB_TOK_KW_TIMESERIES, &tok)) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after TimeSeries", NULL) != CDB_OK)
            return NULL;
        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_TIMESERIES;
        if (parse_timeseries_args(ctx, n) != 0)
            return NULL;
        return n;
    }
    if (match(ctx, CDB_TOK_KW_VECTORSEARCH, &tok)) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after VectorSearch", NULL) != CDB_OK)
            return NULL;
        ast_node *src = parse_source(ctx);
        if (!src)
            return NULL;
        if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after VectorSearch source", NULL) != CDB_OK)
            return NULL;
        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_VECTOR_SEARCH;
        n->as.vector_search.input = src;
        if (parse_vector_search_args(ctx, n) != 0)
            return NULL;
        return n;
    }
    if (match(ctx, CDB_TOK_KW_TRAVERSE, &tok)) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after Traverse", NULL) != CDB_OK)
            return NULL;
        ast_node *src = parse_source(ctx);
        if (!src)
            return NULL;
        if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after Traverse source", NULL) != CDB_OK)
            return NULL;
        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_TRAVERSE;
        n->as.traverse.input = src;
        if (parse_traverse_args(ctx, n) != 0)
            return NULL;
        return n;
    }
    if (match(ctx, CDB_TOK_KW_HYBRIDRANK, &tok)) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after HybridRank", NULL) != CDB_OK)
            return NULL;
        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_HYBRID_RANK;
        if (parse_hybrid_rank_args(ctx, n) != 0)
            return NULL;
        return n;
    }
    {
        /* AsofJoin(..) and Union(..) are plain identifiers to the lexer; dispatch
         * on the identifier text before the bare-identifier Scan fallback. */
        cdb_token peek;
        if (cdb_lexer_peek(&ctx->lex, &peek) == CDB_OK && peek.kind == CDB_TOK_IDENT
            && (cdb_token_equals_ci(&peek, "AsofJoin") || cdb_token_equals_ci(&peek, "asof_join"))) {
            cdb_lexer_next(&ctx->lex, &tok);
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after AsofJoin", NULL) != CDB_OK)
                return NULL;
            ast_node *left = parse_source(ctx);
            if (!left)
                return NULL;
            if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after AsofJoin left", NULL) != CDB_OK)
                return NULL;
            ast_node *right = parse_source(ctx);
            if (!right)
                return NULL;
            if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after AsofJoin right", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_ASOF_JOIN;
            n->as.asof_join.left = left;
            n->as.asof_join.right = right;
            if (parse_asof_join_args(ctx, n) != 0)
                return NULL;
            return n;
        }
        if (cdb_lexer_peek(&ctx->lex, &peek) == CDB_OK && peek.kind == CDB_TOK_IDENT
            && cdb_token_equals_ci(&peek, "Union")) {
            cdb_lexer_next(&ctx->lex, &tok);
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after Union", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_UNION;
            n->as.union_node.n_branches = 0;
            do {
                ast_node *b = parse_branch(ctx);
                if (!b)
                    return NULL;
                if (n->as.union_node.n_branches >= MAX_KEYS) {
                    set_error(ctx, &peek, "Too many union branches");
                    return NULL;
                }
                n->as.union_node.branches[n->as.union_node.n_branches++] = b;
            } while (match(ctx, CDB_TOK_COMMA, NULL));
            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after Union branches", NULL) != CDB_OK)
                return NULL;
            if (n->as.union_node.n_branches < 2) {
                set_error(ctx, &peek, "Union requires at least two branches");
                return NULL;
            }
            return n;
        }
    }

    if (match(ctx, CDB_TOK_KW_SCAN, &tok)) {
        if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after Scan", NULL) != CDB_OK)
            return NULL;
        cdb_token name_tok;
        if (expect(ctx, CDB_TOK_STRING, "Expected store name string in Scan(...)", &name_tok)
            != CDB_OK)
            return NULL;
        if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after Scan(string)", NULL) != CDB_OK)
            return NULL;

        char buf[128];
        size_t len = 0;
        cdb_token_unescape_string(&name_tok, buf, sizeof(buf), &len);

        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_SCAN;
        n->as.scan.store_name = pool_strdup(ctx, buf, len);
        n->as.scan.len = len;

        ctx->active_store = n->as.scan.store_name;
        ctx->active_store_len = len;
        return n;
    }

    if (match(ctx, CDB_TOK_IDENT, &tok)) {
        /* Bare table/pool name identifier */
        ast_node *n = alloc_node(ctx);
        if (!n)
            return NULL;
        n->tag = CDB_QUERY_NODE_SCAN;
        n->as.scan.store_name = pool_strdup(ctx, tok.start, (size_t)tok.len);
        n->as.scan.len = (size_t)tok.len;

        ctx->active_store = n->as.scan.store_name;
        ctx->active_store_len = n->as.scan.len;
        return n;
    }

    if (match(ctx, CDB_TOK_LPAREN, NULL)) {
        if (!depth_enter(ctx))
            return NULL; /* bound recursion (CWE-674, F2) */
        ast_node *sub = parse_query(ctx);
        depth_leave(ctx);
        if (!sub)
            return NULL;
        if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after subquery", NULL) != CDB_OK)
            return NULL;
        return sub;
    }

    set_error(ctx, NULL, "Expected valid source (Scan, table name, or subquery)");
    return NULL;
}

/* Parses pipeline stages: | filter(...) | sort(...) | limit(...) */
static ast_node *parse_pipeline(compiler_ctx *ctx, ast_node *source)
{
    ast_node *cur = source;

    while (match(ctx, CDB_TOK_PIPE, NULL) || match(ctx, CDB_TOK_PIPE_FWD, NULL)) {
        cdb_token stage_tok;
        if (cdb_lexer_next(&ctx->lex, &stage_tok) != CDB_OK)
            return NULL;

        /* Filter stage: | filter(expr) */
        if (stage_tok.kind == CDB_TOK_KW_FILTER || cdb_token_equals_ci(&stage_tok, "filter")
            || cdb_token_equals_ci(&stage_tok, "where")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after filter", NULL) != CDB_OK)
                return NULL;
            ast_expr *cond = parse_expr(ctx);
            if (!cond)
                return NULL;
            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after filter condition", NULL) != CDB_OK)
                return NULL;

            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_FILTER;
            n->as.filter.input = cur;
            n->as.filter.cond = cond;
            cur = n;
            continue;
        }

        /* Limit stage: | limit(count [, offset]) */
        if (stage_tok.kind == CDB_TOK_KW_LIMIT || cdb_token_equals_ci(&stage_tok, "limit")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after limit", NULL) != CDB_OK)
                return NULL;
            cdb_token cnt_tok;
            if (expect(ctx, CDB_TOK_INT, "Expected integer count in limit(...)", &cnt_tok)
                != CDB_OK)
                return NULL;
            uint64_t count = (uint64_t)cnt_tok.num_val.i64;
            uint64_t offset = 0;
            if (match(ctx, CDB_TOK_COMMA, NULL)) {
                cdb_token off_tok;
                if (expect(ctx, CDB_TOK_INT, "Expected integer offset in limit(count, offset)",
                           &off_tok)
                    != CDB_OK)
                    return NULL;
                offset = (uint64_t)off_tok.num_val.i64;
            }
            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after limit arguments", NULL) != CDB_OK)
                return NULL;

            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_LIMIT;
            n->as.limit.input = cur;
            n->as.limit.count = count;
            n->as.limit.offset = offset;
            cur = n;
            continue;
        }

        /* Sort stage: | sort(key1 [ASC|DESC], ...) */
        if (stage_tok.kind == CDB_TOK_KW_SORT || cdb_token_equals_ci(&stage_tok, "sort")
            || cdb_token_equals_ci(&stage_tok, "order")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after sort", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_SORT;
            n->as.sort.input = cur;
            n->as.sort.n_keys = 0;

            do {
                ast_expr *kexpr = parse_expr(ctx);
                if (!kexpr)
                    return NULL;
                uint8_t dir = CDB_SORT_ASC;
                uint8_t nulls = CDB_NULLS_LAST;
                if (match(ctx, CDB_TOK_KW_DESC, NULL))
                    dir = CDB_SORT_DESC;
                else if (match(ctx, CDB_TOK_KW_ASC, NULL))
                    dir = CDB_SORT_ASC;

                if (match(ctx, CDB_TOK_KW_NULLS, NULL)) {
                    if (match(ctx, CDB_TOK_KW_FIRST, NULL))
                        nulls = CDB_NULLS_FIRST;
                    else if (match(ctx, CDB_TOK_KW_LAST, NULL))
                        nulls = CDB_NULLS_LAST;
                }
                if (n->as.sort.n_keys < MAX_KEYS) {
                    size_t ki = n->as.sort.n_keys++;
                    n->as.sort.keys[ki].expr = kexpr;
                    n->as.sort.keys[ki].dir = dir;
                    n->as.sort.keys[ki].nulls = nulls;
                }
            } while (match(ctx, CDB_TOK_COMMA, NULL));

            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after sort keys", NULL) != CDB_OK)
                return NULL;
            cur = n;
            continue;
        }

        /* Window stage: | window(field: "ts", size: ..., step: ...) */
        if (stage_tok.kind == CDB_TOK_KW_WINDOW || cdb_token_equals_ci(&stage_tok, "window")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after window", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_WINDOW;
            n->as.window.input = cur;
            n->as.window.type = CDB_WINDOW_TUMBLING;
            n->as.window.time_field = pool_strdup(ctx, "ts", 2);
            n->as.window.time_field_len = 2;
            n->as.window.size_ns = 60000;
            n->as.window.step_ns = 60000;

            while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
                cdb_token arg_name;
                if (cdb_lexer_next(&ctx->lex, &arg_name) != CDB_OK)
                    return NULL;
                if (expect(ctx, CDB_TOK_COLON, "Expected ':' after argument name", NULL) != CDB_OK)
                    return NULL;
                if (cdb_token_equals_ci(&arg_name, "field")) {
                    cdb_token ftok;
                    if (cdb_lexer_next(&ctx->lex, &ftok) != CDB_OK)
                        return NULL;
                    char fbuf[128];
                    size_t flen = 0;
                    cdb_token_unescape_string(&ftok, fbuf, sizeof(fbuf), &flen);
                    n->as.window.time_field = pool_strdup(ctx, fbuf, flen);
                    n->as.window.time_field_len = flen;
                } else if (cdb_token_equals_ci(&arg_name, "size")) {
                    cdb_token stok;
                    if (expect(ctx, CDB_TOK_INT, "Expected integer size", &stok) != CDB_OK)
                        return NULL;
                    n->as.window.size_ns = (uint64_t)stok.num_val.i64;
                } else if (cdb_token_equals_ci(&arg_name, "step")) {
                    cdb_token stok;
                    if (expect(ctx, CDB_TOK_INT, "Expected integer step", &stok) != CDB_OK)
                        return NULL;
                    n->as.window.step_ns = (uint64_t)stok.num_val.i64;
                    n->as.window.type = CDB_WINDOW_SLIDING;
                }
                match(ctx, CDB_TOK_COMMA, NULL);
            }
            cur = n;
            continue;
        }

        /* Project / Select stage: | project(field1, field2 AS alias) */
        if (stage_tok.kind == CDB_TOK_KW_PROJECT || cdb_token_equals_ci(&stage_tok, "project")
            || stage_tok.kind == CDB_TOK_KW_SELECT || cdb_token_equals_ci(&stage_tok, "select")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after project/select", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_PROJECT;
            n->as.project.input = cur;
            n->as.project.passthrough = 0;
            n->as.project.n_outputs = 0;

            do {
                ast_expr *pexpr = parse_expr(ctx);
                if (!pexpr)
                    return NULL;
                const char *alias = NULL;
                size_t alen = 0;
                if (match(ctx, CDB_TOK_KW_AS, NULL) || match(ctx, CDB_TOK_COLON, NULL)) {
                    cdb_token atok;
                    if (expect(ctx, CDB_TOK_IDENT, "Expected alias identifier", &atok) != CDB_OK)
                        return NULL;
                    alias = pool_strdup(ctx, atok.start, (size_t)atok.len);
                    alen = (size_t)atok.len;
                } else if (pexpr->tag == CDB_QUERY_EXPR_FIELD) {
                    alias = pexpr->as.field.path;
                    alen = pexpr->as.field.len;
                }
                if (n->as.project.n_outputs < MAX_OUTPUTS) {
                    size_t oi = n->as.project.n_outputs++;
                    n->as.project.outputs[oi].expr = pexpr;
                    n->as.project.outputs[oi].alias = alias;
                    n->as.project.outputs[oi].alias_len = alen;
                }
            } while (match(ctx, CDB_TOK_COMMA, NULL));

            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after project list", NULL) != CDB_OK)
                return NULL;
            cur = n;
            continue;
        }

        /* Aggregate stage (#35): aggregate([by: [g, ...],] out, ...) */
        if (stage_tok.kind == CDB_TOK_KW_AGGREGATE || cdb_token_equals_ci(&stage_tok, "aggregate")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after aggregate", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_AGGREGATE;
            n->as.aggregate.input = cur;
            n->as.aggregate.n_groups = 0;
            n->as.aggregate.n_aggs = 0;

            cdb_token bytok;
            int done = 0;
            if (cdb_lexer_peek(&ctx->lex, &bytok) == CDB_OK
                && (bytok.kind == CDB_TOK_KW_BY || cdb_token_equals_ci(&bytok, "by"))) {
                cdb_lexer_next(&ctx->lex, &bytok); /* consume 'by' */
                if (expect(ctx, CDB_TOK_COLON, "Expected ':' after 'by'", NULL) != CDB_OK)
                    return NULL;
                if (expect(ctx, CDB_TOK_LBRACKET, "Expected '[' for group list", NULL) != CDB_OK)
                    return NULL;
                do {
                    ast_expr *g = parse_expr(ctx);
                    if (!g)
                        return NULL;
                    if (n->as.aggregate.n_groups >= MAX_OUTPUTS) {
                        set_error(ctx, &bytok, "Too many group keys");
                        return NULL;
                    }
                    n->as.aggregate.groups[n->as.aggregate.n_groups++] = g;
                } while (match(ctx, CDB_TOK_COMMA, NULL));
                if (expect(ctx, CDB_TOK_RBRACKET, "Expected ']' after group list", NULL) != CDB_OK)
                    return NULL;
                if (match(ctx, CDB_TOK_RPAREN, NULL))
                    done = 1; /* groups only */
                else if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after 'by' list", NULL) != CDB_OK)
                    return NULL;
            }
            if (!done) {
                do {
                    if (parse_agg_output(ctx, n) != 0)
                        return NULL;
                } while (match(ctx, CDB_TOK_COMMA, NULL));
                if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after aggregate outputs", NULL)
                    != CDB_OK)
                    return NULL;
            }
            if (n->as.aggregate.n_groups == 0 && n->as.aggregate.n_aggs == 0) {
                set_error(ctx, &stage_tok, "aggregate requires a group or an output");
                return NULL;
            }
            cur = n;
            continue;
        }

        /* Text-search stage (#35): text_search(query: "..", fields: [..], ..) */
        if (stage_tok.kind == CDB_TOK_KW_TEXTSEARCH || cdb_token_equals_ci(&stage_tok, "text_search")
            || cdb_token_equals_ci(&stage_tok, "textsearch")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after text_search", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_TEXT_SEARCH;
            n->as.text_search.input = cur;
            if (parse_text_search_args(ctx, n) != 0)
                return NULL;
            cur = n;
            continue;
        }

        /* Vector-search stage (#35): vector_search(field: .., near: .., k: ..) */
        if (stage_tok.kind == CDB_TOK_KW_VECTORSEARCH
            || cdb_token_equals_ci(&stage_tok, "vector_search")
            || cdb_token_equals_ci(&stage_tok, "vectorsearch")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after vector_search", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_VECTOR_SEARCH;
            n->as.vector_search.input = cur;
            if (parse_vector_search_args(ctx, n) != 0)
                return NULL;
            cur = n;
            continue;
        }

        /* Traverse stage (#35): traverse(link: .., dir: .., min: .., max: ..) */
        if (stage_tok.kind == CDB_TOK_KW_TRAVERSE || cdb_token_equals_ci(&stage_tok, "traverse")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after traverse", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_TRAVERSE;
            n->as.traverse.input = cur;
            if (parse_traverse_args(ctx, n) != 0)
                return NULL;
            cur = n;
            continue;
        }

        /* Hybrid-rank stage (#35): hybrid_rank(branches: [..], weights: [..]) */
        if (stage_tok.kind == CDB_TOK_KW_HYBRIDRANK
            || cdb_token_equals_ci(&stage_tok, "hybrid_rank")
            || cdb_token_equals_ci(&stage_tok, "hybridrank")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after hybrid_rank", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_HYBRID_RANK;
            if (parse_hybrid_rank_args(ctx, n) != 0)
                return NULL;
            cur = n;
            continue;
        }

        /* As-of join stage (#35): asof_join(<right>, left_time:.., right_time:..) */
        if (stage_tok.kind == CDB_TOK_KW_ASOF_JOIN || cdb_token_equals_ci(&stage_tok, "asof_join")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after asof_join", NULL) != CDB_OK)
                return NULL;
            ast_node *right = parse_source(ctx);
            if (!right)
                return NULL;
            if (expect(ctx, CDB_TOK_COMMA, "Expected ',' after asof_join source", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_ASOF_JOIN;
            n->as.asof_join.left = cur;
            n->as.asof_join.right = right;
            if (parse_asof_join_args(ctx, n) != 0)
                return NULL;
            cur = n;
            continue;
        }

        /* Unnest stage (#35): unnest(expr [AS item]) */
        if (stage_tok.kind == CDB_TOK_KW_UNNEST || cdb_token_equals_ci(&stage_tok, "unnest")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after unnest", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_UNNEST;
            n->as.unnest.input = cur;
            n->as.unnest.array_expr = parse_expr(ctx);
            if (!n->as.unnest.array_expr)
                return NULL;
            n->as.unnest.item_alias = "item";
            n->as.unnest.item_len = 4;
            n->as.unnest.idx_alias = NULL;
            n->as.unnest.idx_len = 0;
            if (match(ctx, CDB_TOK_KW_AS, NULL)) {
                cdb_token itok;
                if (expect(ctx, CDB_TOK_IDENT, "Expected item alias after AS", &itok) != CDB_OK)
                    return NULL;
                n->as.unnest.item_alias = pool_strdup(ctx, itok.start, (size_t)itok.len);
                if (!n->as.unnest.item_alias)
                    return NULL;
                n->as.unnest.item_len = (size_t)itok.len;
            }
            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after unnest", NULL) != CDB_OK)
                return NULL;
            cur = n;
            continue;
        }

        /* Union stage (#35): union(src [, src ...]) — concatenates (UNION ALL) */
        if (cdb_token_equals_ci(&stage_tok, "union")) {
            if (expect(ctx, CDB_TOK_LPAREN, "Expected '(' after union", NULL) != CDB_OK)
                return NULL;
            ast_node *n = alloc_node(ctx);
            if (!n)
                return NULL;
            n->tag = CDB_QUERY_NODE_UNION;
            n->as.union_node.n_branches = 0;
            n->as.union_node.branches[n->as.union_node.n_branches++] = cur;
            do {
                ast_node *b = parse_branch(ctx);
                if (!b)
                    return NULL;
                if (n->as.union_node.n_branches >= MAX_KEYS) {
                    set_error(ctx, &stage_tok, "Too many union branches");
                    return NULL;
                }
                n->as.union_node.branches[n->as.union_node.n_branches++] = b;
            } while (match(ctx, CDB_TOK_COMMA, NULL));
            if (expect(ctx, CDB_TOK_RPAREN, "Expected ')' after union branches", NULL) != CDB_OK)
                return NULL;
            cur = n;
            continue;
        }

        set_error(ctx, &stage_tok, "Unknown pipeline stage");
        return NULL;
    }

    return cur;
}

/* Parse top-level query (either SQL-style or Pipeline-style) */
static ast_node *parse_query(compiler_ctx *ctx)
{
    /* Optional QUERY name(...) */
    if (match(ctx, CDB_TOK_KW_QUERY, NULL)) {
        cdb_token qname;
        if (expect(ctx, CDB_TOK_IDENT, "Expected query name identifier", &qname) != CDB_OK)
            return NULL;
        if (match(ctx, CDB_TOK_LPAREN, NULL)) {
            while (!match(ctx, CDB_TOK_RPAREN, NULL)) {
                cdb_token ptok;
                if (cdb_lexer_next(&ctx->lex, &ptok) != CDB_OK)
                    return NULL;
                match(ctx, CDB_TOK_COMMA, NULL);
            }
        }
    }

    /* Declarative SQL syntax */
    if (match(ctx, CDB_TOK_KW_SELECT, NULL)) {
        project_item selects[MAX_OUTPUTS];
        size_t n_selects = 0;
        int is_star = 0;

        if (match(ctx, CDB_TOK_STAR, NULL)) {
            is_star = 1;
        } else {
            do {
                ast_expr *se = parse_expr(ctx);
                if (!se)
                    return NULL;
                const char *alias = NULL;
                size_t alen = 0;
                if (match(ctx, CDB_TOK_KW_AS, NULL) || match(ctx, CDB_TOK_COLON, NULL)) {
                    cdb_token atok;
                    if (expect(ctx, CDB_TOK_IDENT, "Expected alias name", &atok) != CDB_OK)
                        return NULL;
                    alias = pool_strdup(ctx, atok.start, (size_t)atok.len);
                    alen = (size_t)atok.len;
                } else if (se->tag == CDB_QUERY_EXPR_FIELD) {
                    alias = se->as.field.path;
                    alen = se->as.field.len;
                }
                if (n_selects < MAX_OUTPUTS) {
                    selects[n_selects].expr = se;
                    selects[n_selects].alias = alias;
                    selects[n_selects].alias_len = alen;
                    n_selects++;
                }
            } while (match(ctx, CDB_TOK_COMMA, NULL));
        }

        if (expect(ctx, CDB_TOK_KW_FROM, "Expected FROM clause in SELECT query", NULL) != CDB_OK)
            return NULL;
        ast_node *cur = parse_source(ctx);
        if (!cur)
            return NULL;

        /* Check for JOIN clauses */
        while (match(ctx, CDB_TOK_KW_JOIN, NULL) || match(ctx, CDB_TOK_KW_INNER, NULL)
               || match(ctx, CDB_TOK_KW_LEFT, NULL)) {
            uint8_t kind = CDB_JOIN_INNER;
            if (ctx->lex.peeked.kind == CDB_TOK_KW_LEFT) {
                kind = CDB_JOIN_LEFT_OUTER;
                match(ctx, CDB_TOK_KW_OUTER, NULL);
                expect(ctx, CDB_TOK_KW_JOIN, "Expected JOIN after LEFT", NULL);
            } else if (ctx->lex.peeked.kind == CDB_TOK_KW_INNER) {
                expect(ctx, CDB_TOK_KW_JOIN, "Expected JOIN after INNER", NULL);
            }
            ast_node *right = parse_source(ctx);
            if (!right)
                return NULL;
            if (expect(ctx, CDB_TOK_KW_ON, "Expected ON in JOIN clause", NULL) != CDB_OK)
                return NULL;
            ast_expr *jcond = parse_expr(ctx);
            if (!jcond)
                return NULL;

            ast_node *jn = alloc_node(ctx);
            if (!jn)
                return NULL;
            jn->tag = CDB_QUERY_NODE_JOIN;
            jn->as.join.left = cur;
            jn->as.join.right = right;
            jn->as.join.kind = kind;
            jn->as.join.cond = jcond;
            cur = jn;
        }

        /* Check for WHERE / FILTER */
        if (match(ctx, CDB_TOK_KW_WHERE, NULL) || match(ctx, CDB_TOK_KW_FILTER, NULL)) {
            ast_expr *wcond = parse_expr(ctx);
            if (!wcond)
                return NULL;
            ast_node *fn = alloc_node(ctx);
            if (!fn)
                return NULL;
            fn->tag = CDB_QUERY_NODE_FILTER;
            fn->as.filter.input = cur;
            fn->as.filter.cond = wcond;
            cur = fn;
        }

        /* A trailing pipeline (| stage ...) applies to the FROM source before
         * projection, so e.g. `SELECT c FROM Scan(s) | traverse(...)` projects the
         * reached rows, not the Scan seeds (combolite-core#196). parse_pipeline is a
         * no-op when no `| stage` follows, so plain SELECT queries are unchanged. */
        cur = parse_pipeline(ctx, cur);
        if (!cur)
            return NULL;

        /* Check for SORT / ORDER BY */
        if (match(ctx, CDB_TOK_KW_ORDER, NULL) || match(ctx, CDB_TOK_KW_SORT, NULL)) {
            expect(ctx, CDB_TOK_KW_BY, "Expected BY after ORDER/SORT", NULL);
            ast_node *sn = alloc_node(ctx);
            if (!sn)
                return NULL;
            sn->tag = CDB_QUERY_NODE_SORT;
            sn->as.sort.input = cur;
            sn->as.sort.n_keys = 0;

            do {
                ast_expr *kexpr = parse_expr(ctx);
                if (!kexpr)
                    return NULL;
                uint8_t dir = CDB_SORT_ASC;
                uint8_t nulls = CDB_NULLS_LAST;
                if (match(ctx, CDB_TOK_KW_DESC, NULL))
                    dir = CDB_SORT_DESC;
                else if (match(ctx, CDB_TOK_KW_ASC, NULL))
                    dir = CDB_SORT_ASC;

                if (match(ctx, CDB_TOK_KW_NULLS, NULL)) {
                    if (match(ctx, CDB_TOK_KW_FIRST, NULL))
                        nulls = CDB_NULLS_FIRST;
                    else if (match(ctx, CDB_TOK_KW_LAST, NULL))
                        nulls = CDB_NULLS_LAST;
                }
                if (sn->as.sort.n_keys < MAX_KEYS) {
                    size_t ki = sn->as.sort.n_keys++;
                    sn->as.sort.keys[ki].expr = kexpr;
                    sn->as.sort.keys[ki].dir = dir;
                    sn->as.sort.keys[ki].nulls = nulls;
                }
            } while (match(ctx, CDB_TOK_COMMA, NULL));
            cur = sn;
        }

        /* Apply projection if not SELECT * */
        if (!is_star && n_selects > 0) {
            ast_node *pn = alloc_node(ctx);
            if (!pn)
                return NULL;
            pn->tag = CDB_QUERY_NODE_PROJECT;
            pn->as.project.input = cur;
            pn->as.project.passthrough = 0;
            pn->as.project.n_outputs = n_selects;
            for (size_t i = 0; i < n_selects; ++i) {
                pn->as.project.outputs[i] = selects[i];
            }
            cur = pn;
        }

        /* Check for LIMIT */
        if (match(ctx, CDB_TOK_KW_LIMIT, NULL)) {
            cdb_token ltok;
            if (expect(ctx, CDB_TOK_INT, "Expected integer in LIMIT", &ltok) != CDB_OK)
                return NULL;
            uint64_t count = (uint64_t)ltok.num_val.i64;
            uint64_t offset = 0;
            if (match(ctx, CDB_TOK_KW_OFFSET, NULL) || match(ctx, CDB_TOK_COMMA, NULL)) {
                cdb_token otok;
                if (expect(ctx, CDB_TOK_INT, "Expected integer in OFFSET", &otok) != CDB_OK)
                    return NULL;
                offset = (uint64_t)otok.num_val.i64;
            }
            ast_node *ln = alloc_node(ctx);
            if (!ln)
                return NULL;
            ln->tag = CDB_QUERY_NODE_LIMIT;
            ln->as.limit.input = cur;
            ln->as.limit.count = count;
            ln->as.limit.offset = offset;
            cur = ln;
        }

        return cur;
    }

    /* Pipeline / Flux syntax */
    ast_node *src_node = parse_source(ctx);
    if (!src_node)
        return NULL;
    return parse_pipeline(ctx, src_node);
}

/* Recursive AST Serializer to CMBQ binary wire format */
static cdb_status serialize_expr(cdb_query_writer *w, const ast_expr *e)
{
    if (!e)
        return CDB_E_INVALID_ARG;
    switch (e->tag) {
    case CDB_QUERY_EXPR_LITERAL:
        return cdb_query_write_expr_literal(w, e->as.literal.bytes, e->as.literal.len);

    case CDB_QUERY_EXPR_FIELD:
        return cdb_query_write_expr_field(w, e->as.field.path, e->as.field.len);

    case CDB_QUERY_EXPR_PARAM:
        if (e->as.param.name) {
            return cdb_query_write_expr_param_named(w, e->as.param.name, e->as.param.name_len);
        }
        return cdb_query_write_expr_param_index(w, e->as.param.index);

    case CDB_QUERY_EXPR_UNARY: {
        cdb_status s = cdb_query_write_expr_unary(w, e->as.unary.op);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, e->as.unary.child);
    }

    case CDB_QUERY_EXPR_BINARY: {
        cdb_status s = cdb_query_write_expr_binary(w, e->as.binary.op);
        if (s != CDB_OK)
            return s;
        s = serialize_expr(w, e->as.binary.left);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, e->as.binary.right);
    }

    case CDB_QUERY_EXPR_CALL: {
        cdb_status s = cdb_query_write_expr_call(w, e->as.call.fn_id, e->as.call.n_args);
        if (s != CDB_OK)
            return s;
        for (uint16_t i = 0; i < e->as.call.n_args; ++i) {
            s = serialize_expr(w, e->as.call.args[i]);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    default: return CDB_E_INVALID_ARG;
    }
}

static cdb_status serialize_node(cdb_query_writer *w, const ast_node *n)
{
    if (!n)
        return CDB_E_INVALID_ARG;
    switch (n->tag) {
    case CDB_QUERY_NODE_SCAN: return cdb_query_write_scan(w, n->as.scan.store_name, n->as.scan.len);
    case CDB_QUERY_NODE_TIMESERIES:
        return cdb_query_write_timeseries(w, n->as.timeseries.store_name,
                                          n->as.timeseries.store_len, n->as.timeseries.series,
                                          n->as.timeseries.from_ts, n->as.timeseries.to_ts);

    case CDB_QUERY_NODE_FILTER: {
        cdb_status s = cdb_query_write_filter(w);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.filter.input);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, n->as.filter.cond);
    }

    case CDB_QUERY_NODE_PROJECT: {
        cdb_status s =
            cdb_query_write_project(w, n->as.project.passthrough, n->as.project.n_outputs);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.project.input);
        if (s != CDB_OK)
            return s;
        for (size_t i = 0; i < n->as.project.n_outputs; ++i) {
            s = cdb_query_write_project_output(w, n->as.project.outputs[i].alias,
                                               n->as.project.outputs[i].alias_len);
            if (s != CDB_OK)
                return s;
            s = serialize_expr(w, n->as.project.outputs[i].expr);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    case CDB_QUERY_NODE_LIMIT: {
        cdb_status s = cdb_query_write_limit(w, n->as.limit.count, n->as.limit.offset);
        if (s != CDB_OK)
            return s;
        return serialize_node(w, n->as.limit.input);
    }

    case CDB_QUERY_NODE_SORT: {
        cdb_status s = cdb_query_write_sort(w, n->as.sort.n_keys);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.sort.input);
        if (s != CDB_OK)
            return s;
        for (size_t i = 0; i < n->as.sort.n_keys; ++i) {
            s = serialize_expr(w, n->as.sort.keys[i].expr);
            if (s != CDB_OK)
                return s;
            s = cdb_query_write_sort_key_suffix(w, n->as.sort.keys[i].dir,
                                                n->as.sort.keys[i].nulls);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    case CDB_QUERY_NODE_JOIN: {
        cdb_status s = cdb_query_write_join(w, n->as.join.kind);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.join.left);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.join.right);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, n->as.join.cond);
    }

    case CDB_QUERY_NODE_WINDOW: {
        cdb_status s = cdb_query_write_window(w, n->as.window.type, n->as.window.time_field,
                                              n->as.window.time_field_len, n->as.window.size_ns,
                                              n->as.window.step_ns);
        if (s != CDB_OK)
            return s;
        return serialize_node(w, n->as.window.input);
    }

    /* ----- #35: the 8 formerly text-unreachable operators ----- */
    case CDB_QUERY_NODE_UNION: {
        cdb_status s = cdb_query_write_union(w, n->as.union_node.n_branches);
        if (s != CDB_OK)
            return s;
        for (size_t i = 0; i < n->as.union_node.n_branches; ++i) {
            s = serialize_node(w, n->as.union_node.branches[i]);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    case CDB_QUERY_NODE_AGGREGATE: {
        cdb_status s =
            cdb_query_write_aggregate(w, n->as.aggregate.n_groups, n->as.aggregate.n_aggs);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.aggregate.input);
        if (s != CDB_OK)
            return s;
        for (size_t i = 0; i < n->as.aggregate.n_groups; ++i) {
            s = serialize_expr(w, n->as.aggregate.groups[i]);
            if (s != CDB_OK)
                return s;
        }
        for (size_t i = 0; i < n->as.aggregate.n_aggs; ++i) {
            s = cdb_query_write_aggregate_output(w, n->as.aggregate.aggs[i].alias,
                                                 n->as.aggregate.aggs[i].alias_len,
                                                 n->as.aggregate.aggs[i].fn);
            if (s != CDB_OK)
                return s;
            s = serialize_expr(w, n->as.aggregate.aggs[i].expr);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    case CDB_QUERY_NODE_TRAVERSE: {
        cdb_status s = cdb_query_write_traverse(w, n->as.traverse.link_type, n->as.traverse.link_len,
                                                n->as.traverse.dir, n->as.traverse.min_hops,
                                                n->as.traverse.max_hops);
        if (s != CDB_OK)
            return s;
        return serialize_node(w, n->as.traverse.input);
    }

    case CDB_QUERY_NODE_TEXT_SEARCH: {
        cdb_status s = cdb_query_write_text_search(w, n->as.text_search.mode, n->as.text_search.limit,
                                                   n->as.text_search.query,
                                                   n->as.text_search.query_len,
                                                   n->as.text_search.n_fields);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.text_search.input);
        if (s != CDB_OK)
            return s;
        for (size_t i = 0; i < n->as.text_search.n_fields; ++i) {
            s = cdb_query_write_field_name(w, n->as.text_search.fields[i],
                                           n->as.text_search.field_lens[i]);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    case CDB_QUERY_NODE_VECTOR_SEARCH: {
        cdb_status s = cdb_query_write_vector_search(w, n->as.vector_search.field,
                                                     n->as.vector_search.field_len,
                                                     n->as.vector_search.k,
                                                     n->as.vector_search.metric);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.vector_search.input);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, n->as.vector_search.near_expr);
    }

    case CDB_QUERY_NODE_HYBRID_RANK: {
        cdb_status s = cdb_query_write_hybrid_rank(w, n->as.hybrid_rank.fuse,
                                                   n->as.hybrid_rank.n_branches);
        if (s != CDB_OK)
            return s;
        for (size_t i = 0; i < n->as.hybrid_rank.n_branches; ++i) {
            s = serialize_node(w, n->as.hybrid_rank.branches[i]);
            if (s != CDB_OK)
                return s;
            s = cdb_query_write_branch_weight(w, n->as.hybrid_rank.weights[i]);
            if (s != CDB_OK)
                return s;
        }
        return CDB_OK;
    }

    case CDB_QUERY_NODE_ASOF_JOIN: {
        cdb_status s =
            cdb_query_write_asof_join(w, n->as.asof_join.kind, n->as.asof_join.tolerance_ns);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.asof_join.left);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.asof_join.right);
        if (s != CDB_OK)
            return s;
        s = serialize_expr(w, n->as.asof_join.left_time);
        if (s != CDB_OK)
            return s;
        s = serialize_expr(w, n->as.asof_join.right_time);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, n->as.asof_join.match_cond);
    }

    case CDB_QUERY_NODE_UNNEST: {
        cdb_status s = cdb_query_write_unnest(w, n->as.unnest.item_alias, n->as.unnest.item_len,
                                              n->as.unnest.idx_alias, n->as.unnest.idx_len);
        if (s != CDB_OK)
            return s;
        s = serialize_node(w, n->as.unnest.input);
        if (s != CDB_OK)
            return s;
        return serialize_expr(w, n->as.unnest.array_expr);
    }

    default: return CDB_E_INVALID_ARG;
    }
}

cdb_status cdb_compile_query(const char *src, size_t len, cdb_catalog *cat, uint8_t *wire_buf,
                             size_t wire_cap, size_t *out_wire_len, cdb_compile_error *err)
{
    if (!src || !wire_buf || wire_cap == 0)
        return CDB_E_INVALID_ARG;

    compiler_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    cdb_lexer_init(&ctx.lex, src, len);
    ctx.cat = cat;
    ctx.err = err;

    ast_node *root = parse_query(&ctx);
    if (!root) {
        if (!err || err->msg[0] == '\0') {
            set_error(&ctx, NULL, "Failed to parse query syntax");
        }
        /* An over-255 field path fails closed with a dedicated status rather
         * than silently truncating to the wrong field (#36 FR3). */
        if (ctx.path_overflow)
            return CDB_E_OVERFLOW;
        /* Over-depth input fails closed with the dedicated status (CWE-674, F2). */
        if (ctx.depth_exceeded)
            return CDB_E_DEPTH;
        return CDB_E_INVALID_ARG;
    }

    cdb_query_writer w;
    cdb_query_writer_init(&w, wire_buf, wire_cap);
    cdb_status s = cdb_query_writer_begin(&w);
    if (s != CDB_OK)
        return s;

    s = serialize_node(&w, root);
    if (s != CDB_OK)
        return s;

    size_t wlen = cdb_query_writer_len(&w);
    if (out_wire_len)
        *out_wire_len = wlen;

    /* Validate compiled wire format */
    size_t root_off = 0;
    return cdb_query_validate(wire_buf, wlen, &root_off);
}

/* Stored procedure variable registry */
typedef struct proc_var {
    const char *name;
    size_t len;
    uint8_t reg;
} proc_var;

typedef struct proc_compiler {
    cdb_lexer lex;
    cdb_catalog *cat;
    cdb_compile_error *err;
    proc_var vars[MAX_VARS];
    uint8_t n_vars;
    uint8_t next_reg;
} proc_compiler;

static uint8_t proc_get_or_alloc_var(proc_compiler *pc, const char *name, size_t len)
{
    for (uint8_t i = 0; i < pc->n_vars; ++i) {
        if (pc->vars[i].len == len && memcmp(pc->vars[i].name, name, len) == 0) {
            return pc->vars[i].reg;
        }
    }
    if (pc->n_vars < MAX_VARS && pc->next_reg < CDB_PROC_MAX_REGISTERS) {
        uint8_t r = pc->next_reg++;
        pc->vars[pc->n_vars].name = name;
        pc->vars[pc->n_vars].len = len;
        pc->vars[pc->n_vars].reg = r;
        pc->n_vars++;
        return r;
    }
    return 0;
}

static int proc_match(proc_compiler *pc, cdb_token_kind kind, cdb_token *out_tok)
{
    cdb_token tok;
    if (cdb_lexer_peek(&pc->lex, &tok) != CDB_OK)
        return 0;
    if (tok.kind == kind) {
        cdb_lexer_next(&pc->lex, &tok);
        if (out_tok)
            *out_tok = tok;
        return 1;
    }
    return 0;
}

static cdb_status proc_expect(proc_compiler *pc, cdb_token_kind kind, const char *msg,
                              cdb_token *out_tok)
{
    cdb_token tok;
    cdb_status s = cdb_lexer_next(&pc->lex, &tok);
    if (s != CDB_OK) {
        if (pc->err) {
            pc->err->line = pc->lex.line;
            pc->err->col = pc->lex.col;
            snprintf(pc->err->msg, sizeof(pc->err->msg), "%s", "Unexpected end of input");
        }
        return s;
    }
    if (tok.kind != kind) {
        if (pc->err) {
            pc->err->line = tok.line;
            pc->err->col = tok.col;
            snprintf(pc->err->msg, sizeof(pc->err->msg), "%s", msg);
        }
        return CDB_E_INVALID_ARG;
    }
    if (out_tok)
        *out_tok = tok;
    return CDB_OK;
}

/* Set the compile error at the current input position (the next token if one is
 * present, else the lexer cursor). Used when a required operand is absent so a
 * handler can fail closed with a located, human-readable message (F-C1c). */
static void proc_set_err(proc_compiler *pc, const char *msg)
{
    if (!pc->err)
        return;
    cdb_token tok;
    int have = (cdb_lexer_peek(&pc->lex, &tok) == CDB_OK);
    pc->err->line = have ? tok.line : pc->lex.line;
    pc->err->col = have ? tok.col : pc->lex.col;
    snprintf(pc->err->msg, sizeof(pc->err->msg), "%s", msg);
}

static int proc_match_str(proc_compiler *pc, const char *s)
{
    cdb_token tok;
    if (cdb_lexer_peek(&pc->lex, &tok) != CDB_OK)
        return 0;
    if (cdb_token_equals_ci(&tok, s)) {
        cdb_lexer_next(&pc->lex, &tok);
        return 1;
    }
    return 0;
}

static uint8_t proc_alloc_temp_reg(proc_compiler *pc)
{
    if (pc->next_reg < CDB_PROC_MAX_REGISTERS) {
        return pc->next_reg++;
    }
    return 0;
}

static int proc_is_ident_or_kw(cdb_token_kind k)
{
    return k == CDB_TOK_IDENT || (k >= CDB_TOK_KW_QUERY && k <= CDB_TOK_KW_FIELD);
}

/* Loads a string literal of any length. The free end of the bytecode buffer is
 * the working memory, as the core has no other of the right size: the text is
 * unescaped at its very end and encoded just above the program, clear of the
 * bytes the load itself adds (opcode, register, length). A literal that does not fit is an error,
 * never a shortened string, and the error stays in the writer: callers of optional operands do not
 * look at the status, and their register would keep its previous value. */
static cdb_status write_string_const(proc_compiler *pc, cdb_proc_writer *pw, uint8_t dst_reg,
                                     const cdb_token *tok)
{
    enum { GAP = 32 };
    size_t raw = (size_t)tok->len + 1u; /* unescaping never lengthens; 1 for its NUL */
    size_t avail, text_len = 0, enc_len;
    uint8_t *enc, *text;
    cdb_status s;

    if (pw->error != CDB_OK)
        return pw->error;
    avail = pw->cap - pw->len;
    if (avail < GAP || avail - GAP < raw) {
        proc_set_err(pc, "Statement too long");
        return (pw->error = CDB_E_BUFFER_TOO_SMALL);
    }
    enc = pw->buf + pw->len + GAP;
    text = pw->buf + pw->cap - raw;
    if ((s = cdb_token_unescape_string(tok, (char *)text, raw, &text_len)) != CDB_OK)
        return (pw->error = s);
    if (!cdb_value_utf8_valid(text, text_len)) {
        proc_set_err(pc, "String literal is not valid UTF-8");
        return (pw->error = CDB_E_INVALID_ARG);
    }
    enc_len = encode_string_val((const char *)text, text_len, enc, (size_t)(text - enc));
    if (enc_len == 0) {
        proc_set_err(pc, "Statement too long");
        return (pw->error = CDB_E_BUFFER_TOO_SMALL);
    }
    return cdb_proc_write_load_const(pw, dst_reg, enc, enc_len);
}

static cdb_status proc_parse_val_to_reg(proc_compiler *pc, cdb_proc_writer *pw, uint8_t dst_reg)
{
    cdb_token tok;
    if (cdb_lexer_peek(&pc->lex, &tok) != CDB_OK)
        return CDB_E_INVALID_ARG;

    if (tok.kind == CDB_TOK_PARAM) {
        cdb_lexer_next(&pc->lex, &tok);
        /* #188: a positional $N (all digits) loads param N directly from the
         * bound params (CDB_BC_LOAD_PARAM), independent of register layout. A
         * named $foo still binds through a named-variable register. Before this,
         * a positional $N mapped to a fresh named-var register that the VM's
         * param pre-load (which fills regs[0..n-1] by index) never reached once
         * the statement had already allocated temp registers, so the value
         * silently read back NULL. */
        {
            const char *pname = tok.start + 1; /* skip '$' */
            size_t pnlen = (tok.len > 0u) ? (size_t)(tok.len - 1u) : 0u;
            int all_digits = (pnlen > 0u);
            size_t di;
            for (di = 0u; di < pnlen; ++di) {
                if (pname[di] < '0' || pname[di] > '9') {
                    all_digits = 0;
                    break;
                }
            }
            if (all_digits) {
                unsigned long idx = strtoul(pname, NULL, 10);
                if (idx > 255ul)
                    return CDB_E_INVALID_ARG;
                return cdb_proc_write_load_param(pw, dst_reg, (uint8_t)idx);
            }
        }
        uint8_t src_reg = proc_get_or_alloc_var(pc, tok.start, (size_t)tok.len);
        cdb_proc_write_move(pw, dst_reg, src_reg);
        return CDB_OK;
    }
    if (tok.kind == CDB_TOK_INT) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t enc[16];
        size_t elen = encode_int_val(tok.num_val.i64, enc, sizeof(enc));
        return cdb_proc_write_load_const(pw, dst_reg, enc, elen);
    }
    if (tok.kind == CDB_TOK_FLOAT) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t enc[16];
        size_t elen = encode_f64_val(tok.num_val.f64, enc, sizeof(enc));
        return cdb_proc_write_load_const(pw, dst_reg, enc, elen);
    }
    if (tok.kind == CDB_TOK_STRING) {
        cdb_lexer_next(&pc->lex, &tok);
        return write_string_const(pc, pw, dst_reg, &tok);
    }
    if (tok.kind == CDB_TOK_KW_TRUE || tok.kind == CDB_TOK_KW_FALSE) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t enc[8];
        size_t elen = encode_bool_val(tok.kind == CDB_TOK_KW_TRUE ? 1 : 0, enc, sizeof(enc));
        return cdb_proc_write_load_const(pw, dst_reg, enc, elen);
    }
    if (tok.kind == CDB_TOK_KW_NULL) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t enc[8];
        size_t elen = encode_null_val(enc, sizeof(enc));
        return cdb_proc_write_load_const(pw, dst_reg, enc, elen);
    }
    if (proc_is_ident_or_kw(tok.kind)) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t enc[256];
        size_t elen = encode_string_val(tok.start, (size_t)tok.len, enc, sizeof(enc));
        return cdb_proc_write_load_const(pw, dst_reg, enc, elen);
    }
    return CDB_E_INVALID_ARG;
}

static cdb_status proc_parse_arg(proc_compiler *pc, cdb_proc_writer *pw, uint8_t dst_reg)
{
    cdb_token tok, next_tok;
    if (cdb_lexer_peek(&pc->lex, &tok) == CDB_OK && proc_is_ident_or_kw(tok.kind)) {
        cdb_lexer save = pc->lex;
        cdb_lexer_next(&pc->lex, &tok);
        if (cdb_lexer_peek(&pc->lex, &next_tok) == CDB_OK && next_tok.kind == CDB_TOK_COLON) {
            cdb_lexer_next(&pc->lex, &next_tok);
        } else {
            pc->lex = save;
        }
    }
    return proc_parse_val_to_reg(pc, pw, dst_reg);
}

/* Required-operand wrappers (F-C1c, gorovehq/combolite-core#10): a statement's
 * MANDATORY operand is parsed fail-CLOSED -- on a missing/invalid value the
 * handler must stop and report, not discard the status and emit a partial/no-op
 * program with CDB_OK. Genuinely optional clauses keep using proc_match* /
 * proc_parse_* directly. `what` names the operand for the error message. */
static cdb_status proc_require_val(proc_compiler *pc, cdb_proc_writer *pw, uint8_t dst_reg,
                                   const char *what)
{
    cdb_status s = proc_parse_val_to_reg(pc, pw, dst_reg);
    if (s != CDB_OK)
        proc_set_err(pc, what);
    return s;
}

static cdb_status proc_require_arg(proc_compiler *pc, cdb_proc_writer *pw, uint8_t dst_reg,
                                   const char *what)
{
    cdb_status s = proc_parse_arg(pc, pw, dst_reg);
    if (s != CDB_OK)
        proc_set_err(pc, what);
    return s;
}

static cdb_status proc_parse_ref(proc_compiler *pc, cdb_proc_writer *pw, uint8_t r_store,
                                 uint8_t r_entry)
{
    /* Flux forms label the ref ("from: [10, 100]"); the caller consumed the
     * "from"/"to" keyword, so an optional leading ':' separates the label from
     * the value. SQL forms ("FROM 10:100") have no leading ':', so this no-ops. */
    proc_match(pc, CDB_TOK_COLON, NULL);
    int has_bracket = proc_match(pc, CDB_TOK_LBRACKET, NULL);
    cdb_status s = proc_parse_arg(pc, pw, r_store);
    if (s != CDB_OK)
        return s;
    if (proc_match(pc, CDB_TOK_COLON, NULL) || proc_match(pc, CDB_TOK_COMMA, NULL)) {
        s = proc_parse_arg(pc, pw, r_entry);
        if (s != CDB_OK)
            return s;
    }
    if (has_bracket) {
        proc_expect(pc, CDB_TOK_RBRACKET, "Expected ']' after reference", NULL);
    }
    return CDB_OK;
}

/* Required reference wrapper (F-C1c, #10): a mandatory store[:entry] reference
 * parsed fail-closed. See proc_require_val / proc_require_arg. */
static cdb_status proc_require_ref(proc_compiler *pc, cdb_proc_writer *pw, uint8_t r_store,
                                   uint8_t r_entry, const char *what)
{
    cdb_status s = proc_parse_ref(pc, pw, r_store, r_entry);
    if (s != CDB_OK)
        proc_set_err(pc, what);
    return s;
}

static cdb_status proc_compile_statement(proc_compiler *pc, cdb_proc_writer *pw)
{
    cdb_token tok;
    uint8_t base_reg = pc->next_reg;
    uint8_t out_reg = 0;

    if (cdb_lexer_peek(&pc->lex, &tok) != CDB_OK)
        return CDB_E_INVALID_ARG;

    /* LET $var = ... */
    if (tok.kind == CDB_TOK_KW_LET) {
        cdb_lexer_next(&pc->lex, &tok);
        cdb_token var_tok;
        if (proc_expect(pc, CDB_TOK_PARAM, "Expected $variable after LET", &var_tok) != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_expect(pc, CDB_TOK_EQ, "Expected '=' in LET assignment", NULL);
        out_reg = proc_get_or_alloc_var(pc, var_tok.start, (size_t)var_tok.len);
        base_reg = pc->next_reg;

        /* If assigning a literal directly without a command */
        if (cdb_lexer_peek(&pc->lex, &tok) == CDB_OK) {
            if (tok.kind == CDB_TOK_INT || tok.kind == CDB_TOK_FLOAT || tok.kind == CDB_TOK_STRING
                || tok.kind == CDB_TOK_KW_TRUE || tok.kind == CDB_TOK_KW_FALSE
                || tok.kind == CDB_TOK_KW_NULL) {
                return proc_parse_val_to_reg(pc, pw, out_reg);
            }
        }
    } else {
        out_reg = proc_alloc_temp_reg(pc);
    }

    if (cdb_lexer_peek(&pc->lex, &tok) != CDB_OK)
        return CDB_E_INVALID_ARG;

    /* RETURN expr */
    if (tok.kind == CDB_TOK_KW_RETURN) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t src_reg = 0;
        cdb_token ret_tok;
        if (cdb_lexer_peek(&pc->lex, &ret_tok) == CDB_OK && ret_tok.kind == CDB_TOK_PARAM) {
            cdb_lexer_next(&pc->lex, &ret_tok);
            src_reg = proc_get_or_alloc_var(pc, ret_tok.start, (size_t)ret_tok.len);
        } else if (cdb_lexer_peek(&pc->lex, &ret_tok) == CDB_OK
                   && ret_tok.kind != CDB_TOK_SEMICOLON) {
            uint8_t r_tmp = proc_alloc_temp_reg(pc);
            proc_parse_val_to_reg(pc, pw, r_tmp);
            src_reg = r_tmp;
        }
        cdb_proc_write_return(pw, src_reg);
        return CDB_OK;
    }

    /* SAVEPOINT */
    if (cdb_token_equals_ci(&tok, "SAVEPOINT")) {
        cdb_lexer_next(&pc->lex, &tok);
        cdb_token sp_name;
        if (proc_expect(pc, CDB_TOK_IDENT, "Expected savepoint name", &sp_name) != CDB_OK)
            return CDB_E_INVALID_ARG;
        uint8_t sp_id =
            (uint8_t)(sp_name.len > 0 ? (uint8_t)((unsigned char)sp_name.start[0] % 8) : 1u);
        return cdb_proc_write_savepoint(pw, sp_id);
    }

    /* ROLLBACK */
    if (cdb_token_equals_ci(&tok, "ROLLBACK")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "TO");
        cdb_token sp_name;
        if (proc_expect(pc, CDB_TOK_IDENT, "Expected savepoint name after ROLLBACK TO", &sp_name)
            != CDB_OK)
            return CDB_E_INVALID_ARG;
        uint8_t sp_id =
            (uint8_t)(sp_name.len > 0 ? (uint8_t)((unsigned char)sp_name.start[0] % 8) : 1u);
        return cdb_proc_write_rollback_to(pw, sp_id);
    }

    /* RELEASE */
    if (cdb_token_equals_ci(&tok, "RELEASE")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "SAVEPOINT");
        cdb_token sp_name;
        if (proc_expect(pc, CDB_TOK_IDENT, "Expected savepoint name after RELEASE", &sp_name)
            != CDB_OK)
            return CDB_E_INVALID_ARG;
        uint8_t sp_id =
            (uint8_t)(sp_name.len > 0 ? (uint8_t)((unsigned char)sp_name.start[0] % 8) : 1u);
        return cdb_proc_write_release_sp(pw, sp_id);
    }

    /* COMPACT / compact(...) */
    if (cdb_token_equals_ci(&tok, "COMPACT") || cdb_token_equals_ci(&tok, "compact")) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_max = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        uint8_t zero_enc[16];
        size_t zlen = encode_int_val(0, zero_enc, sizeof(zero_enc));
        cdb_proc_write_load_const(pw, r_max, zero_enc, zlen);

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (!proc_match(pc, CDB_TOK_RPAREN, NULL)) {
                proc_parse_arg(pc, pw, r_max);
                proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after compact(...) argument", NULL);
            }
        } else {
            if (proc_match_str(pc, "MAX")) {
                proc_parse_val_to_reg(pc, pw, r_max);
            }
        }
        m_args[0] = r_max;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_COMPACT, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* RECLAIM / reclaim() */
    if (cdb_token_equals_ci(&tok, "RECLAIM") || cdb_token_equals_ci(&tok, "reclaim")) {
        cdb_lexer_next(&pc->lex, &tok);
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            proc_match(pc, CDB_TOK_RPAREN, NULL);
        }
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_RECLAIM, 0, NULL);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* RECONCILE / reconcile() */
    if (cdb_token_equals_ci(&tok, "RECONCILE") || cdb_token_equals_ci(&tok, "reconcile")) {
        cdb_lexer_next(&pc->lex, &tok);
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            proc_match(pc, CDB_TOK_RPAREN, NULL);
        }
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_RECONCILE, 0, NULL);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* PEER / SET PEER / peer(id) */
    if (cdb_token_equals_ci(&tok, "PEER") || cdb_token_equals_ci(&tok, "peer")
        || cdb_token_equals_ci(&tok, "set_peer")) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_peer = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_peer, "Expected peer id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after peer(id)", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_peer, "Expected peer id") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_peer;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_SET_PEER, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (tok.kind == CDB_TOK_KW_SET && cdb_token_equals_ci(&tok, "SET")) {
        cdb_lexer save = pc->lex;
        cdb_lexer_next(&pc->lex, &tok);
        cdb_token sub_tok;
        if (cdb_lexer_peek(&pc->lex, &sub_tok) == CDB_OK
            && (cdb_token_equals_ci(&sub_tok, "PEER") || sub_tok.kind == CDB_TOK_KW_PEER)) {
            cdb_lexer_next(&pc->lex, &sub_tok);
            uint8_t r_peer = proc_alloc_temp_reg(pc);
            uint8_t m_args[1];
            if (proc_require_val(pc, pw, r_peer, "Expected peer id after SET PEER") != CDB_OK)
                return CDB_E_INVALID_ARG;
            m_args[0] = r_peer;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_SET_PEER, 1, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (cdb_lexer_peek(&pc->lex, &sub_tok) == CDB_OK
                   && (cdb_token_equals_ci(&sub_tok, "RETENTION")
                       || sub_tok.kind == CDB_TOK_KW_RETENTION)) {
            cdb_lexer_next(&pc->lex, &sub_tok);
            proc_match_str(pc, "TIMESERIES");
            proc_match_str(pc, "TS");
            uint8_t r_store = proc_alloc_temp_reg(pc);
            uint8_t r_series = proc_alloc_temp_reg(pc);
            uint8_t r_age = proc_alloc_temp_reg(pc);
            uint8_t m_args[3];
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "SERIES");
            if (proc_require_val(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "AGE");
            if (proc_require_val(pc, pw, r_age, "Expected retention age after AGE") != CDB_OK)
                return CDB_E_INVALID_ARG;
            m_args[0] = r_store;
            m_args[1] = r_series;
            m_args[2] = r_age;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_RETENTION, 3, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else {
            pc->lex = save;
        }
    }

    /* SYNC / sync(...) */
    if (cdb_token_equals_ci(&tok, "SYNC") || cdb_token_equals_ci(&tok, "sync")
        || cdb_token_equals_ci(&tok, "sync_import")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "IMPORT");
        uint8_t r_slice = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_slice, "Expected slice") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after sync(...)", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_slice, "Expected slice") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_slice;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_SYNC_IMPORT, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* CHECK ROTATION / CHECK PERM / check_rotation() / check_perm(...) */
    if (cdb_token_equals_ci(&tok, "check_rotation")) {
        cdb_lexer_next(&pc->lex, &tok);
        if (proc_match(pc, CDB_TOK_LPAREN, NULL))
            proc_match(pc, CDB_TOK_RPAREN, NULL);
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CHECK_ROTATION, 0, NULL);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (cdb_token_equals_ci(&tok, "check_perm")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '(' after check_perm", NULL);
        uint8_t r_pid = proc_alloc_temp_reg(pc);
        uint8_t r_scope = proc_alloc_temp_reg(pc);
        uint8_t r_perms = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];
        if (proc_require_arg(pc, pw, r_pid, "Expected principal id") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_scope, "Expected scope") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_perms, "Expected perms") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after check_perm arguments", NULL)
            != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_pid;
        m_args[1] = r_scope;
        m_args[2] = r_perms;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CHECK_PERM, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (tok.kind == CDB_TOK_KW_CHECK || cdb_token_equals_ci(&tok, "CHECK")) {
        cdb_lexer_next(&pc->lex, &tok);
        if (proc_match_str(pc, "ROTATION")) {
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CHECK_ROTATION, 0, NULL);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (proc_match_str(pc, "PERM") || proc_match_str(pc, "PERMISSION")
                   || proc_match_str(pc, "PERMS")) {
            uint8_t r_pid = proc_alloc_temp_reg(pc);
            uint8_t r_scope = proc_alloc_temp_reg(pc);
            uint8_t r_perms = proc_alloc_temp_reg(pc);
            uint8_t m_args[3];
            if (proc_require_val(pc, pw, r_pid, "Expected principal id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match_str(pc, "SCOPE")) {
                if (proc_require_val(pc, pw, r_scope, "Expected scope after SCOPE") != CDB_OK)
                    return CDB_E_INVALID_ARG;
            } else {
                uint8_t zenc[16];
                size_t zl = encode_int_val(0, zenc, sizeof(zenc));
                cdb_proc_write_load_const(pw, r_scope, zenc, zl);
            }
            if (proc_match_str(pc, "PERMS") || proc_match_str(pc, "PERM")) {
                if (proc_require_val(pc, pw, r_perms, "Expected perms after PERMS") != CDB_OK)
                    return CDB_E_INVALID_ARG;
            } else {
                uint8_t renc[16];
                size_t rl = encode_int_val(1, renc, sizeof(renc));
                cdb_proc_write_load_const(pw, r_perms, renc, rl);
            }
            m_args[0] = r_pid;
            m_args[1] = r_scope;
            m_args[2] = r_perms;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CHECK_PERM, 3, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        }
    }

    /* ROTATE / rotate(...) */
    if (cdb_token_equals_ci(&tok, "ROTATE") || cdb_token_equals_ci(&tok, "rotate")
        || cdb_token_equals_ci(&tok, "rotate_key")) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_target = proc_alloc_temp_reg(pc);
        uint8_t r_id = proc_alloc_temp_reg(pc);
        uint8_t r_uri = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_target, "Expected rotate target") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                proc_parse_arg(pc, pw, r_id);
                if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                    proc_parse_arg(pc, pw, r_uri);
                } else {
                    r_uri = r_id;
                    uint8_t zenc[16];
                    size_t zl = encode_int_val(0, zenc, sizeof(zenc));
                    r_id = proc_alloc_temp_reg(pc);
                    cdb_proc_write_load_const(pw, r_id, zenc, zl);
                }
            }
            proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after rotate(...)", NULL);
        } else {
            if (proc_match_str(pc, "MASTER")) {
                uint8_t zenc[16];
                size_t zl = encode_int_val(0, zenc, sizeof(zenc));
                cdb_proc_write_load_const(pw, r_target, zenc, zl);
                cdb_proc_write_load_const(pw, r_id, zenc, zl);
                proc_match_str(pc, "KEY");
                if (proc_require_val(pc, pw, r_uri, "Expected key uri after ROTATE MASTER")
                    != CDB_OK)
                    return CDB_E_INVALID_ARG;
            } else if (proc_match_str(pc, "ENCLAVE")) {
                uint8_t oenc[16];
                size_t ol = encode_int_val(1, oenc, sizeof(oenc));
                cdb_proc_write_load_const(pw, r_target, oenc, ol);
                if (proc_require_val(pc, pw, r_id, "Expected enclave id") != CDB_OK)
                    return CDB_E_INVALID_ARG;
                proc_match_str(pc, "KEY");
                if (proc_require_val(pc, pw, r_uri, "Expected key uri") != CDB_OK)
                    return CDB_E_INVALID_ARG;
            } else {
                proc_set_err(pc, "Expected MASTER or ENCLAVE after ROTATE");
                return CDB_E_INVALID_ARG;
            }
        }
        m_args[0] = r_target;
        m_args[1] = r_id;
        m_args[2] = r_uri;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_ROTATE_KEY, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* ENCLAVE / create_enclave(...) / open_enclave(...) */
    if (cdb_token_equals_ci(&tok, "create_enclave") || cdb_token_equals_ci(&tok, "open_enclave")) {
        int is_open = cdb_token_equals_ci(&tok, "open_enclave");
        uint8_t mut_op = is_open ? CDB_MUT_OPEN_ENCLAVE : CDB_MUT_CREATE_ENCLAVE;
        uint8_t r_arg = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        /* One operand (M27, spec 14.3.4): create_enclave(key_ref) -- the ID is
         * assigned from the shared counter; open_enclave(id) -- the key comes
         * from the directory record. A second argument is rejected. */
        if (proc_require_arg(pc, pw, r_arg,
                             is_open ? "Expected enclave id" : "Expected enclave key")
            != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_arg;
        cdb_proc_write_call_mutation_ex(pw, out_reg, mut_op, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (tok.kind == CDB_TOK_KW_OPEN || cdb_token_equals_ci(&tok, "OPEN")) {
        uint8_t r_eid = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "ENCLAVE");
        /* OPEN ENCLAVE <id> -- the key comes from the directory record, not the
         * statement (M27, spec 14.3.4). */
        if (proc_require_val(pc, pw, r_eid, "Expected enclave id") != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_eid;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_OPEN_ENCLAVE, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* REGISTER / register_principal(...) */
    if (cdb_token_equals_ci(&tok, "register_principal")
        || (tok.kind == CDB_TOK_KW_REGISTER && cdb_token_equals_ci(&tok, "REGISTER"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "PRINCIPAL");
        uint8_t r_pid = proc_alloc_temp_reg(pc);
        uint8_t r_tid = proc_alloc_temp_reg(pc);
        uint8_t r_pk = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_pid, "Expected principal id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_tid, "Expected tenant id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_pk, "Expected public key") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_pid, "Expected principal id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "TENANT");
            if (proc_require_val(pc, pw, r_tid, "Expected tenant id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "PUBKEY");
            if (proc_require_val(pc, pw, r_pk, "Expected public key") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_pid;
        m_args[1] = r_tid;
        m_args[2] = r_pk;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_REGISTER_PRIN, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* GRANT / grant_role(...) */
    if (cdb_token_equals_ci(&tok, "grant_role")
        || (tok.kind == CDB_TOK_KW_GRANT && cdb_token_equals_ci(&tok, "GRANT"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "ROLE");
        uint8_t r_rid = proc_alloc_temp_reg(pc);
        uint8_t r_pid = proc_alloc_temp_reg(pc);
        uint8_t r_scope = proc_alloc_temp_reg(pc);
        uint8_t r_perms = proc_alloc_temp_reg(pc);
        uint8_t m_args[4];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_rid, "Expected role id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_pid, "Expected principal id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_scope, "Expected scope") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_perms, "Expected perms") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_rid, "Expected role id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "TO");
            if (proc_require_val(pc, pw, r_pid, "Expected principal id after TO") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match_str(pc, "SCOPE")) {
                if (proc_require_val(pc, pw, r_scope, "Expected scope after SCOPE") != CDB_OK)
                    return CDB_E_INVALID_ARG;
            } else {
                uint8_t zenc[16];
                size_t zl = encode_int_val(0, zenc, sizeof(zenc));
                cdb_proc_write_load_const(pw, r_scope, zenc, zl);
            }
            proc_match_str(pc, "PERMS");
            if (proc_require_val(pc, pw, r_perms, "Expected perms") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_pid;
        m_args[1] = r_rid;
        m_args[2] = r_scope;
        m_args[3] = r_perms;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_GRANT_ROLE, 4, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* DROP / drop_trigger(...) / drop_store(...) */
    if (cdb_token_equals_ci(&tok, "drop_trigger")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_name = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        if (proc_require_arg(pc, pw, r_name, "Expected trigger name") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_name;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TRIGGER_UNREG, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (cdb_token_equals_ci(&tok, "drop_store")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_sid = proc_alloc_temp_reg(pc);
        uint8_t m_args[1];
        if (proc_require_arg(pc, pw, r_sid, "Expected store id") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_sid;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_DROP_STORE, 1, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (tok.kind == CDB_TOK_KW_DROP || cdb_token_equals_ci(&tok, "DROP")) {
        cdb_lexer_next(&pc->lex, &tok);
        if (proc_match_str(pc, "TRIGGER")) {
            uint8_t r_name = proc_alloc_temp_reg(pc);
            uint8_t m_args[1];
            if (proc_require_val(pc, pw, r_name, "Expected trigger name") != CDB_OK)
                return CDB_E_INVALID_ARG;
            m_args[0] = r_name;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TRIGGER_UNREG, 1, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (proc_match_str(pc, "STORE")) {
            uint8_t r_sid = proc_alloc_temp_reg(pc);
            uint8_t m_args[1];
            if (proc_require_val(pc, pw, r_sid, "Expected store id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            m_args[0] = r_sid;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_DROP_STORE, 1, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        }
    }

    /* CREATE */
    if (tok.kind == CDB_TOK_KW_CREATE || cdb_token_equals_ci(&tok, "CREATE")) {
        cdb_lexer_next(&pc->lex, &tok);
        if (proc_match_str(pc, "ENCLAVE")) {
            uint8_t r_key = proc_alloc_temp_reg(pc);
            uint8_t m_args[1];
            /* CREATE ENCLAVE KEY <key_ref> -- the ID is assigned from the shared
             * counter (M27, spec 14.3.4). KEY is required, so the old id operand
             * (CREATE ENCLAVE <id> KEY ...) is rejected. */
            if (!proc_match_str(pc, "KEY")) {
                proc_set_err(pc, "Expected KEY after ENCLAVE");
                return CDB_E_INVALID_ARG;
            }
            if (proc_require_val(pc, pw, r_key, "Expected enclave key") != CDB_OK)
                return CDB_E_INVALID_ARG;
            m_args[0] = r_key;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CREATE_ENCLAVE, 1, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (proc_match_str(pc, "TRIGGER")) {
            uint8_t r_name = proc_alloc_temp_reg(pc);
            uint8_t r_store = proc_alloc_temp_reg(pc);
            uint8_t r_ev = proc_alloc_temp_reg(pc);
            uint8_t r_proc = proc_alloc_temp_reg(pc);
            uint8_t r_depth = proc_alloc_temp_reg(pc);
            uint8_t m_args[5];
            if (proc_require_val(pc, pw, r_name, "Expected trigger name") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "ON");
            if (proc_require_val(pc, pw, r_store, "Expected store after ON") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "AFTER");
            cdb_token ev_tok;
            uint64_t ev_mask = 1;
            if (cdb_lexer_peek(&pc->lex, &ev_tok) == CDB_OK) {
                if (cdb_token_equals_ci(&ev_tok, "INSERT"))
                    ev_mask = 1;
                else if (cdb_token_equals_ci(&ev_tok, "UPDATE"))
                    ev_mask = 2;
                else if (cdb_token_equals_ci(&ev_tok, "DELETE"))
                    ev_mask = 4;
                else if (cdb_token_equals_ci(&ev_tok, "ALL"))
                    ev_mask = 7;
                cdb_lexer_next(&pc->lex, &ev_tok);
            }
            uint8_t ev_enc[16];
            size_t evl = encode_int_val((int64_t)ev_mask, ev_enc, sizeof(ev_enc));
            cdb_proc_write_load_const(pw, r_ev, ev_enc, evl);

            proc_match_str(pc, "EXECUTE");
            if (proc_require_val(pc, pw, r_proc, "Expected procedure after EXECUTE") != CDB_OK)
                return CDB_E_INVALID_ARG;

            uint64_t max_depth = 8;
            if (proc_match_str(pc, "MAX")) {
                proc_match_str(pc, "DEPTH");
                cdb_token dtok;
                if (cdb_lexer_peek(&pc->lex, &dtok) == CDB_OK && dtok.kind == CDB_TOK_INT) {
                    cdb_lexer_next(&pc->lex, &dtok);
                    max_depth = (uint64_t)dtok.num_val.i64;
                }
            }
            uint8_t d_enc[16];
            size_t dl = encode_int_val((int64_t)max_depth, d_enc, sizeof(d_enc));
            cdb_proc_write_load_const(pw, r_depth, d_enc, dl);

            m_args[0] = r_name;
            m_args[1] = r_store;
            m_args[2] = r_ev;
            m_args[3] = r_proc;
            m_args[4] = r_depth;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TRIGGER_REG, 5, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (proc_match_str(pc, "LINK")) {
            proc_match_str(pc, "TYPE");
            uint8_t r_name = proc_alloc_temp_reg(pc);
            uint8_t r_card = proc_alloc_temp_reg(pc);
            uint8_t r_enf = proc_alloc_temp_reg(pc);
            uint8_t r_inv = proc_alloc_temp_reg(pc);
            uint8_t m_args[4];
            if (proc_require_val(pc, pw, r_name, "Expected link type name") != CDB_OK)
                return CDB_E_INVALID_ARG;

            uint64_t card = 3;
            if (proc_match_str(pc, "CARDINALITY")) {
                /* Written as <left>:<right> (three tokens: 1:1, 1:N, N:M). An
                 * all-in-one token ("1:1") is also tolerated for back-compat. */
                cdb_token ctok;
                if (cdb_lexer_peek(&pc->lex, &ctok) == CDB_OK) {
                    if (cdb_token_equals_ci(&ctok, "1:1")) {
                        card = 1;
                        cdb_lexer_next(&pc->lex, &ctok);
                    } else if (cdb_token_equals_ci(&ctok, "1:N")) {
                        card = 2;
                        cdb_lexer_next(&pc->lex, &ctok);
                    } else if (cdb_token_equals_ci(&ctok, "N:M")) {
                        card = 3;
                        cdb_lexer_next(&pc->lex, &ctok);
                    } else {
                        cdb_token left, right;
                        cdb_lexer_next(&pc->lex, &left);     /* left side */
                        proc_match(pc, CDB_TOK_COLON, NULL); /* ':' */
                        int have_right = (cdb_lexer_peek(&pc->lex, &right) == CDB_OK);
                        if (have_right)
                            cdb_lexer_next(&pc->lex, &right);
                        int left_one = (left.kind == CDB_TOK_INT && left.num_val.i64 == 1);
                        int right_one =
                            (have_right && right.kind == CDB_TOK_INT && right.num_val.i64 == 1);
                        if (left_one && right_one)
                            card = 1; /* 1:1 */
                        else if (left_one)
                            card = 2; /* 1:N */
                        else
                            card = 3; /* N:M */
                    }
                }
            }
            uint8_t c_enc[16];
            size_t cl = encode_int_val((int64_t)card, c_enc, sizeof(c_enc));
            cdb_proc_write_load_const(pw, r_card, c_enc, cl);

            uint64_t enf = proc_match_str(pc, "ENFORCED") ? 1 : 0;
            uint8_t enf_enc[16];
            size_t el = encode_int_val((int64_t)enf, enf_enc, sizeof(enf_enc));
            cdb_proc_write_load_const(pw, r_enf, enf_enc, el);

            uint64_t inv = 0;
            if (proc_match_str(pc, "INVERSE")) {
                cdb_token itok;
                if (cdb_lexer_peek(&pc->lex, &itok) == CDB_OK && itok.kind == CDB_TOK_INT) {
                    cdb_lexer_next(&pc->lex, &itok);
                    inv = (uint64_t)itok.num_val.i64;
                }
            }
            uint8_t inv_enc[16];
            size_t il = encode_int_val((int64_t)inv, inv_enc, sizeof(inv_enc));
            cdb_proc_write_load_const(pw, r_inv, inv_enc, il);

            m_args[0] = r_name;
            m_args[1] = r_card;
            m_args[2] = r_enf;
            m_args[3] = r_inv;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_LINK_DEF_TYPE, 4, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (proc_match_str(pc, "STORE")) {
            uint8_t r_name = proc_alloc_temp_reg(pc);
            uint8_t r_model = proc_alloc_temp_reg(pc);
            uint8_t m_args[2];
            if (proc_require_val(pc, pw, r_name, "Expected store name") != CDB_OK)
                return CDB_E_INVALID_ARG;
            /* MODEL is optional (defaults to document); but when present it must
             * be followed by a recognized model type -- reject fail-open on a
             * missing/unknown type rather than silently defaulting (F-C1c). */
            uint64_t model = 2;
            if (proc_match_str(pc, "MODEL")) {
                cdb_token mtok;
                int matched = 0;
                if (cdb_lexer_peek(&pc->lex, &mtok) == CDB_OK) {
                    if (cdb_token_equals_ci(&mtok, "relational")
                        || cdb_token_equals_ci(&mtok, "table")) {
                        model = 1;
                        matched = 1;
                    } else if (cdb_token_equals_ci(&mtok, "document")
                               || cdb_token_equals_ci(&mtok, "doc")) {
                        model = 2;
                        matched = 1;
                    } else if (cdb_token_equals_ci(&mtok, "vector")
                               || cdb_token_equals_ci(&mtok, "vec")) {
                        model = 3;
                        matched = 1;
                    } else if (cdb_token_equals_ci(&mtok, "timeseries")
                               || cdb_token_equals_ci(&mtok, "ts")) {
                        model = 4;
                        matched = 1;
                    } else if (cdb_token_equals_ci(&mtok, "link")
                               || cdb_token_equals_ci(&mtok, "links")) {
                        model = 5;
                        matched = 1;
                    } else if (mtok.kind == CDB_TOK_INT) {
                        model = (uint64_t)mtok.num_val.i64;
                        matched = 1;
                    }
                    if (matched)
                        cdb_lexer_next(&pc->lex, &mtok);
                }
                if (!matched) {
                    cdb_token bad;
                    int have = (cdb_lexer_peek(&pc->lex, &bad) == CDB_OK);
                    if (pc->err) {
                        pc->err->line = have ? bad.line : pc->lex.line;
                        pc->err->col = have ? bad.col : pc->lex.col;
                        snprintf(pc->err->msg, sizeof(pc->err->msg), "%s",
                                 "Expected a store model after MODEL");
                    }
                    return CDB_E_INVALID_ARG;
                }
            }
            uint8_t m_enc[16];
            size_t ml = encode_int_val((int64_t)model, m_enc, sizeof(m_enc));
            cdb_proc_write_load_const(pw, r_model, m_enc, ml);
            m_args[0] = r_name;
            m_args[1] = r_model;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CREATE_STORE, 2, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        } else if (proc_match_str(pc, "SERIES")) {
            uint8_t r_store = proc_alloc_temp_reg(pc);
            uint8_t r_name = proc_alloc_temp_reg(pc);
            uint8_t m_args[2];
            if (proc_require_val(pc, pw, r_store, "Expected series store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_require_val(pc, pw, r_name, "Expected series name") != CDB_OK)
                return CDB_E_INVALID_ARG;
            m_args[0] = r_store;
            m_args[1] = r_name;
            cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_SERIES, 2, m_args);
            pc->next_reg = base_reg;
            return CDB_OK;
        }
    }

    /* Flux create_* */
    if (cdb_token_equals_ci(&tok, "create_trigger")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_name = proc_alloc_temp_reg(pc);
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_ev = proc_alloc_temp_reg(pc);
        uint8_t r_proc = proc_alloc_temp_reg(pc);
        uint8_t r_depth = proc_alloc_temp_reg(pc);
        uint8_t m_args[5];
        if (proc_require_arg(pc, pw, r_name, "Expected trigger name") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_ev, "Expected event mask") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_proc, "Expected procedure") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
            proc_parse_arg(pc, pw, r_depth);
        } else {
            uint8_t d_enc[16];
            size_t dl = encode_int_val(8, d_enc, sizeof(d_enc));
            cdb_proc_write_load_const(pw, r_depth, d_enc, dl);
        }
        proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL);
        m_args[0] = r_name;
        m_args[1] = r_store;
        m_args[2] = r_ev;
        m_args[3] = r_proc;
        m_args[4] = r_depth;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TRIGGER_REG, 5, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (cdb_token_equals_ci(&tok, "create_link_type")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_name = proc_alloc_temp_reg(pc);
        uint8_t r_card = proc_alloc_temp_reg(pc);
        uint8_t r_enf = proc_alloc_temp_reg(pc);
        uint8_t r_inv = proc_alloc_temp_reg(pc);
        uint8_t m_args[4];
        if (proc_require_arg(pc, pw, r_name, "Expected link type name") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_card, "Expected cardinality") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
            proc_parse_arg(pc, pw, r_enf);
        } else {
            uint8_t e_enc[16];
            size_t el = encode_int_val(0, e_enc, sizeof(e_enc));
            cdb_proc_write_load_const(pw, r_enf, e_enc, el);
        }
        if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
            proc_parse_arg(pc, pw, r_inv);
        } else {
            uint8_t i_enc[16];
            size_t il = encode_int_val(0, i_enc, sizeof(i_enc));
            cdb_proc_write_load_const(pw, r_inv, i_enc, il);
        }
        proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL);
        m_args[0] = r_name;
        m_args[1] = r_card;
        m_args[2] = r_enf;
        m_args[3] = r_inv;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_LINK_DEF_TYPE, 4, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (cdb_token_equals_ci(&tok, "create_store")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_name = proc_alloc_temp_reg(pc);
        uint8_t r_model = proc_alloc_temp_reg(pc);
        uint8_t m_args[2];
        if (proc_require_arg(pc, pw, r_name, "Expected store name") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_model, "Expected model") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_name;
        m_args[1] = r_model;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_CREATE_STORE, 2, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }
    if (cdb_token_equals_ci(&tok, "create_series") || cdb_token_equals_ci(&tok, "series")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_name = proc_alloc_temp_reg(pc);
        uint8_t m_args[2];
        if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_name, "Expected series name") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_store;
        m_args[1] = r_name;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_SERIES, 2, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* ADD SCHEMA / add_schema(...) */
    if (cdb_token_equals_ci(&tok, "add_schema") || cdb_token_equals_ci(&tok, "ADD")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "SCHEMA");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_sch = proc_alloc_temp_reg(pc);
        uint8_t m_args[2];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_sch, "Expected schema") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_require_val(pc, pw, r_sch, "Expected schema") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_sch;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_ADD_SCHEMA, 2, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* APPEND / append(...) */
    if (cdb_token_equals_ci(&tok, "append")
        || (tok.kind == CDB_TOK_KW_APPEND && cdb_token_equals_ci(&tok, "APPEND"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "INTO");
        proc_match_str(pc, "TIMESERIES");
        proc_match_str(pc, "TS");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_series = proc_alloc_temp_reg(pc);
        uint8_t r_ts = proc_alloc_temp_reg(pc);
        uint8_t r_val = proc_alloc_temp_reg(pc);
        uint8_t m_args[4];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_ts, "Expected timestamp") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_val, "Expected value") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "SERIES");
            if (proc_require_val(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "TIME");
            if (proc_require_val(pc, pw, r_ts, "Expected timestamp") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "VALUE");
            if (proc_require_val(pc, pw, r_val, "Expected value") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_series;
        m_args[2] = r_ts;
        m_args[3] = r_val;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_APPEND, 4, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* PRUNE / prune(...) */
    if (cdb_token_equals_ci(&tok, "prune")
        || (tok.kind == CDB_TOK_KW_PRUNE && cdb_token_equals_ci(&tok, "PRUNE"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "TIMESERIES");
        proc_match_str(pc, "TS");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_series = proc_alloc_temp_reg(pc);
        uint8_t r_ts = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_ts, "Expected timestamp") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "SERIES");
            if (proc_require_val(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "BEFORE");
            if (proc_require_val(pc, pw, r_ts, "Expected timestamp after BEFORE") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_series;
        m_args[2] = r_ts;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_DROP_BEFORE, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* RETENTION / set_retention(...) */
    if (cdb_token_equals_ci(&tok, "retention") || cdb_token_equals_ci(&tok, "set_retention")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL);
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_series = proc_alloc_temp_reg(pc);
        uint8_t r_age = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];
        if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_series, "Expected series") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_age, "Expected retention age") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_store;
        m_args[1] = r_series;
        m_args[2] = r_age;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_RETENTION, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* APPLY RETENTION / apply_retention(...) */
    if (cdb_token_equals_ci(&tok, "apply_retention")
        || (tok.kind == CDB_TOK_KW_APPLY && cdb_token_equals_ci(&tok, "APPLY"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "RETENTION");
        proc_match_str(pc, "TIMESERIES");
        proc_match_str(pc, "TS");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_series = proc_alloc_temp_reg(pc);
        uint8_t r_ts = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_ts, "Expected timestamp") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "SERIES");
            if (proc_require_val(pc, pw, r_series, "Expected series") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "TIME");
            if (proc_require_val(pc, pw, r_ts, "Expected timestamp") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_series;
        m_args[2] = r_ts;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_APPLY_RET, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* DOWNSAMPLE / downsample(...) */
    if (cdb_token_equals_ci(&tok, "downsample")
        || (tok.kind == CDB_TOK_KW_DOWNSAMPLE && cdb_token_equals_ci(&tok, "DOWNSAMPLE"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "TIMESERIES");
        proc_match_str(pc, "TS");
        uint8_t r_s_store = proc_alloc_temp_reg(pc);
        uint8_t r_s_series = proc_alloc_temp_reg(pc);
        uint8_t r_d_store = proc_alloc_temp_reg(pc);
        uint8_t r_d_series = proc_alloc_temp_reg(pc);
        uint8_t r_step = proc_alloc_temp_reg(pc);
        uint8_t r_from = proc_alloc_temp_reg(pc);
        uint8_t r_to = proc_alloc_temp_reg(pc);
        uint8_t m_args[7];

        /* SOURCE is matched after the optional '(' so the flux form
         * "downsample(source: [..], ...)" sees "source" here, not before the paren. */
        int in_paren = proc_match(pc, CDB_TOK_LPAREN, NULL);
        proc_match_str(pc, "SOURCE");
        proc_match(pc, CDB_TOK_COLON, NULL); /* flux "source:" label separator */
        if (proc_require_ref(pc, pw, r_s_store, r_s_series, "Expected downsample source") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "INTO");
        if (proc_require_ref(pc, pw, r_d_store, r_d_series, "Expected downsample destination")
            != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "STEP");
        proc_match(pc, CDB_TOK_COLON, NULL); /* flux "step: N" label separator */
        if (proc_require_arg(pc, pw, r_step, "Expected downsample step") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "FROM");
        proc_match(pc, CDB_TOK_COLON, NULL); /* flux "from: N" label separator */
        if (proc_require_arg(pc, pw, r_from, "Expected downsample from") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "TO");
        proc_match(pc, CDB_TOK_COLON, NULL); /* flux "to: N" label separator */
        if (proc_require_arg(pc, pw, r_to, "Expected downsample to") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren) {
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        }

        m_args[0] = r_s_store;
        m_args[1] = r_s_series;
        m_args[2] = r_d_store;
        m_args[3] = r_d_series;
        m_args[4] = r_step;
        m_args[5] = r_from;
        m_args[6] = r_to;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TS_DOWNSAMPLE, 7, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* FREE BLOB / free_blob(...) */
    if (cdb_token_equals_ci(&tok, "free_blob")
        || (tok.kind == CDB_TOK_KW_FREE && cdb_token_equals_ci(&tok, "FREE"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "BLOB");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_page = proc_alloc_temp_reg(pc);
        uint8_t r_cnt = proc_alloc_temp_reg(pc);
        uint8_t r_len = proc_alloc_temp_reg(pc);
        uint8_t m_args[4];
        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_page, "Expected page") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                proc_parse_arg(pc, pw, r_cnt);
            } else {
                uint8_t cenc[16];
                size_t cl = encode_int_val(1, cenc, sizeof(cenc));
                cdb_proc_write_load_const(pw, r_cnt, cenc, cl);
            }
            if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                proc_parse_arg(pc, pw, r_len);
            } else {
                uint8_t lenc[16];
                size_t ll = encode_int_val(0, lenc, sizeof(lenc));
                cdb_proc_write_load_const(pw, r_len, lenc, ll);
            }
            proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL);
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "PAGE");
            if (proc_require_val(pc, pw, r_page, "Expected page after PAGE") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match_str(pc, "COUNT")) {
                proc_parse_val_to_reg(pc, pw, r_cnt);
            } else {
                uint8_t cenc[16];
                size_t cl = encode_int_val(1, cenc, sizeof(cenc));
                cdb_proc_write_load_const(pw, r_cnt, cenc, cl);
            }
            if (proc_match_str(pc, "LEN")) {
                proc_parse_val_to_reg(pc, pw, r_len);
            } else {
                uint8_t lenc[16];
                size_t ll = encode_int_val(0, lenc, sizeof(lenc));
                cdb_proc_write_load_const(pw, r_len, lenc, ll);
            }
        }
        m_args[0] = r_store;
        m_args[1] = r_page;
        m_args[2] = r_cnt;
        m_args[3] = r_len;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_BLOB_FREE, 4, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* create_blob(store, content) (#56 FR3) */
    if (cdb_token_equals_ci(&tok, "create_blob")) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_content = proc_alloc_temp_reg(pc);
        uint8_t m_args[2];
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '(' after create_blob", NULL);
        if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_content, "Expected blob content") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_store;
        m_args[1] = r_content;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_BLOB_CREATE, 2, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* read_blob(store, ref) (#56 FR3) */
    if (cdb_token_equals_ci(&tok, "read_blob")) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_ref = proc_alloc_temp_reg(pc);
        uint8_t m_args[2];
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '(' after read_blob", NULL);
        if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_match(pc, CDB_TOK_COMMA, NULL);
        if (proc_require_arg(pc, pw, r_ref, "Expected blob reference") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
            return CDB_E_INVALID_ARG;
        m_args[0] = r_store;
        m_args[1] = r_ref;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_BLOB_READ, 2, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* LINK / link(...) */
    if (cdb_token_equals_ci(&tok, "link")
        || (tok.kind == CDB_TOK_KW_LINK && cdb_token_equals_ci(&tok, "LINK"))) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_type = proc_alloc_temp_reg(pc);
        uint8_t r_s_store = proc_alloc_temp_reg(pc);
        uint8_t r_s_entry = proc_alloc_temp_reg(pc);
        uint8_t r_t_store = proc_alloc_temp_reg(pc);
        uint8_t r_t_entry = proc_alloc_temp_reg(pc);
        uint8_t r_weight = proc_alloc_temp_reg(pc);
        uint8_t r_time = proc_alloc_temp_reg(pc);
        uint8_t m_args[7];

        int in_paren = proc_match(pc, CDB_TOK_LPAREN, NULL);
        if (proc_require_arg(pc, pw, r_type, "Expected link type") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "FROM");
        if (proc_require_ref(pc, pw, r_s_store, r_s_entry, "Expected link source") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "TO");
        if (proc_require_ref(pc, pw, r_t_store, r_t_entry, "Expected link target") != CDB_OK)
            return CDB_E_INVALID_ARG;

        if (proc_match_str(pc, "WEIGHT") || (in_paren && proc_match(pc, CDB_TOK_COMMA, NULL))) {
            proc_parse_arg(pc, pw, r_weight);
        } else {
            uint8_t wenc[16];
            size_t wl = encode_f64_val(1.0, wenc, sizeof(wenc));
            cdb_proc_write_load_const(pw, r_weight, wenc, wl);
        }

        if (proc_match_str(pc, "TIME") || (in_paren && proc_match(pc, CDB_TOK_COMMA, NULL))) {
            proc_parse_arg(pc, pw, r_time);
        } else {
            uint8_t tenc[16];
            size_t tl = encode_int_val(0, tenc, sizeof(tenc));
            cdb_proc_write_load_const(pw, r_time, tenc, tl);
        }
        if (in_paren)
            proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL);

        m_args[0] = r_type;
        m_args[1] = r_s_store;
        m_args[2] = r_s_entry;
        m_args[3] = r_t_store;
        m_args[4] = r_t_entry;
        m_args[5] = r_weight;
        m_args[6] = r_time;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_LINK_ADD, 7, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* REINFORCE / reinforce(...) */
    if (cdb_token_equals_ci(&tok, "reinforce")
        || (tok.kind == CDB_TOK_KW_REINFORCE && cdb_token_equals_ci(&tok, "REINFORCE"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "LINK");
        uint8_t r_type = proc_alloc_temp_reg(pc);
        uint8_t r_s_store = proc_alloc_temp_reg(pc);
        uint8_t r_s_entry = proc_alloc_temp_reg(pc);
        uint8_t r_t_store = proc_alloc_temp_reg(pc);
        uint8_t r_t_entry = proc_alloc_temp_reg(pc);
        uint8_t r_weight = proc_alloc_temp_reg(pc);
        uint8_t r_time = proc_alloc_temp_reg(pc);
        uint8_t m_args[7];

        int in_paren = proc_match(pc, CDB_TOK_LPAREN, NULL);
        if (proc_require_arg(pc, pw, r_type, "Expected link type") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "FROM");
        if (proc_require_ref(pc, pw, r_s_store, r_s_entry, "Expected link source") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "TO");
        if (proc_require_ref(pc, pw, r_t_store, r_t_entry, "Expected link target") != CDB_OK)
            return CDB_E_INVALID_ARG;

        if (proc_match_str(pc, "WEIGHT") || (in_paren && proc_match(pc, CDB_TOK_COMMA, NULL))) {
            proc_parse_arg(pc, pw, r_weight);
        } else {
            uint8_t wenc[16];
            size_t wl = encode_f64_val(1.0, wenc, sizeof(wenc));
            cdb_proc_write_load_const(pw, r_weight, wenc, wl);
        }

        if (proc_match_str(pc, "TIME") || (in_paren && proc_match(pc, CDB_TOK_COMMA, NULL))) {
            proc_parse_arg(pc, pw, r_time);
        } else {
            uint8_t tenc[16];
            size_t tl = encode_int_val(0, tenc, sizeof(tenc));
            cdb_proc_write_load_const(pw, r_time, tenc, tl);
        }
        if (in_paren)
            proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL);

        m_args[0] = r_type;
        m_args[1] = r_s_store;
        m_args[2] = r_s_entry;
        m_args[3] = r_t_store;
        m_args[4] = r_t_entry;
        m_args[5] = r_weight;
        m_args[6] = r_time;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_LINK_REINFORCE, 7, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* UNLINK / unlink(...) */
    if (cdb_token_equals_ci(&tok, "unlink")
        || (tok.kind == CDB_TOK_KW_UNLINK && cdb_token_equals_ci(&tok, "UNLINK"))) {
        cdb_lexer_next(&pc->lex, &tok);
        uint8_t r_type = proc_alloc_temp_reg(pc);
        uint8_t r_s_store = proc_alloc_temp_reg(pc);
        uint8_t r_s_entry = proc_alloc_temp_reg(pc);
        uint8_t r_t_store = proc_alloc_temp_reg(pc);
        uint8_t r_t_entry = proc_alloc_temp_reg(pc);
        uint8_t m_args[5];

        int in_paren = proc_match(pc, CDB_TOK_LPAREN, NULL);
        if (proc_require_arg(pc, pw, r_type, "Expected link type") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "FROM");
        if (proc_require_ref(pc, pw, r_s_store, r_s_entry, "Expected link source") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren)
            proc_match(pc, CDB_TOK_COMMA, NULL);
        proc_match_str(pc, "TO");
        if (proc_require_ref(pc, pw, r_t_store, r_t_entry, "Expected link target") != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (in_paren) {
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        }

        m_args[0] = r_type;
        m_args[1] = r_s_store;
        m_args[2] = r_s_entry;
        m_args[3] = r_t_store;
        m_args[4] = r_t_entry;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_LINK_REMOVE, 5, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* INSERT / insert(...) / table_insert(...) / vec_insert(...) */
    if (cdb_token_equals_ci(&tok, "insert") || cdb_token_equals_ci(&tok, "table_insert")
        || cdb_token_equals_ci(&tok, "vec_insert")
        || (tok.kind == CDB_TOK_KW_INSERT && cdb_token_equals_ci(&tok, "INSERT"))) {
        uint8_t mut_op = CDB_MUT_DOC_INSERT;
        if (cdb_token_equals_ci(&tok, "table_insert"))
            mut_op = CDB_MUT_TABLE_INSERT;
        else if (cdb_token_equals_ci(&tok, "vec_insert"))
            mut_op = CDB_MUT_VEC_INSERT;

        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "INTO");
        if (proc_match_str(pc, "TABLE"))
            mut_op = CDB_MUT_TABLE_INSERT;
        else if (proc_match_str(pc, "VECTORS") || proc_match_str(pc, "VECTOR"))
            mut_op = CDB_MUT_VEC_INSERT;
        else if (proc_match_str(pc, "POOL"))
            mut_op = CDB_MUT_DOC_INSERT_NAMED; /* #188 / ADR-0042: named doc insert */

        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_data = proc_alloc_temp_reg(pc);
        uint8_t r_sum = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];
        uint8_t argc = 2;

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_data, "Expected row/document") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                proc_parse_arg(pc, pw, r_sum);
                argc = 3;
            }
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            /* #188 / ADR-0042: typed document literal for a pool:
             *   INSERT INTO POOL <store> { name: value, ... }
             * Each field name becomes a string constant; the proc VM resolves
             * it to a field-id via the pool's field dictionary (registering a
             * new name) so the field is projectable by Field("name")
             * (CDB_MUT_DOC_INSERT_NAMED). Args: [store, name0, val0, ...]. */
            if (mut_op == CDB_MUT_DOC_INSERT_NAMED) {
                uint8_t doc_args[1u + 2u * CDB_PROC_MAX_INSERT_COLS];
                const char *seen_name[CDB_PROC_MAX_INSERT_COLS];
                size_t seen_len[CDB_PROC_MAX_INSERT_COLS];
                uint8_t nf = 0u;
                cdb_token pk;
                if (proc_expect(pc, CDB_TOK_LBRACE, "Expected '{'", NULL) != CDB_OK)
                    return CDB_E_INVALID_ARG;
                /* Reclaim the unused r_data/r_sum temps for name/value regs. */
                pc->next_reg = (uint8_t)(r_store + 1u);
                doc_args[0] = r_store;
                /* An empty document literal {} is rejected fail-closed: a
                 * document insert must carry at least one named field. */
                if (cdb_lexer_peek(&pc->lex, &pk) == CDB_OK && pk.kind == CDB_TOK_RBRACE) {
                    proc_set_err(pc, "Empty document literal");
                    return CDB_E_INVALID_ARG;
                }
                for (;;) {
                    cdb_token ntok;
                    uint8_t enc[256];
                    size_t elen;
                    uint8_t r_name, r_val;
                    if (nf >= CDB_PROC_MAX_INSERT_COLS) {
                        proc_set_err(pc, "Too many fields in INSERT");
                        return CDB_E_INVALID_ARG;
                    }
                    if (proc_expect(pc, CDB_TOK_IDENT, "Expected field name", &ntok) != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    /* Reject a duplicate field name fail-closed (deterministic at
                     * compile time; a document object cannot carry two fields of
                     * the same name). */
                    {
                        uint8_t si;
                        for (si = 0u; si < nf; si++) {
                            if (seen_len[si] == (size_t)ntok.len
                                && memcmp(seen_name[si], ntok.start, (size_t)ntok.len) == 0) {
                                proc_set_err(pc, "Duplicate field name in document literal");
                                return CDB_E_INVALID_ARG;
                            }
                        }
                        seen_name[nf] = ntok.start;
                        seen_len[nf] = (size_t)ntok.len;
                    }
                    elen = encode_string_val(ntok.start, (size_t)ntok.len, enc, sizeof(enc));
                    if (elen == 0u) {
                        proc_set_err(pc, "Field name too long");
                        return CDB_E_INVALID_ARG;
                    }
                    if (proc_expect(pc, CDB_TOK_COLON, "Expected ':'", NULL) != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    if (pc->next_reg >= CDB_PROC_MAX_REGISTERS) {
                        proc_set_err(pc, "INSERT exceeds register budget");
                        return CDB_E_INVALID_ARG;
                    }
                    r_name = proc_alloc_temp_reg(pc);
                    cdb_proc_write_load_const(pw, r_name, enc, elen);
                    if (pc->next_reg >= CDB_PROC_MAX_REGISTERS) {
                        proc_set_err(pc, "INSERT exceeds register budget");
                        return CDB_E_INVALID_ARG;
                    }
                    r_val = proc_alloc_temp_reg(pc);
                    if (proc_require_val(pc, pw, r_val, "Expected value") != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    doc_args[1u + 2u * nf] = r_name;
                    doc_args[2u + 2u * nf] = r_val;
                    nf++;
                    if (proc_match(pc, CDB_TOK_COMMA, NULL))
                        continue;
                    break;
                }
                if (proc_expect(pc, CDB_TOK_RBRACE, "Expected '}'", NULL) != CDB_OK)
                    return CDB_E_INVALID_ARG;
                cdb_proc_write_call_mutation_ex(pw, out_reg, mut_op,
                                                (uint8_t)(1u + 2u * (unsigned)nf), doc_args);
                pc->next_reg = base_reg;
                return CDB_OK;
            }
            /* ADR-0040 / #166: typed col-list / VALUES form for a table:
             *   INSERT INTO TABLE <store> (col, ...) VALUES (val, ...)
             * Each column name becomes a string constant; the proc VM resolves
             * it to the store's field-id at run time (CDB_MUT_TABLE_INSERT_COLS). */
            if (mut_op == CDB_MUT_TABLE_INSERT && proc_match(pc, CDB_TOK_LPAREN, NULL)) {
                uint8_t cols_args[1u + 2u * CDB_PROC_MAX_INSERT_COLS];
                uint8_t ncols = 0u;
                uint8_t nvals = 0u;
                cdb_token pk;
                /* Disambiguate the typed col-list form from the legacy
                 * "(row-string[, summary])" form by the first token after '(':
                 * an identifier opens a column list, anything else is a row value. */
                if (cdb_lexer_peek(&pc->lex, &pk) != CDB_OK || pk.kind != CDB_TOK_IDENT) {
                    if (proc_require_val(pc, pw, r_data, "Expected row/document") != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                        proc_parse_val_to_reg(pc, pw, r_sum);
                        argc = 3;
                    }
                    if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    m_args[0] = r_store;
                    m_args[1] = r_data;
                    m_args[2] = r_sum;
                    cdb_proc_write_call_mutation_ex(pw, out_reg, mut_op, argc, m_args);
                    pc->next_reg = base_reg;
                    return CDB_OK;
                }
                /* Reclaim the unused r_data/r_sum temps for the name/value regs. */
                pc->next_reg = (uint8_t)(r_store + 1u);
                cols_args[0] = r_store;
                for (;;) {
                    cdb_token ntok;
                    uint8_t enc[256];
                    size_t elen;
                    uint8_t r_name;
                    if (ncols >= CDB_PROC_MAX_INSERT_COLS) {
                        proc_set_err(pc, "Too many columns in INSERT");
                        return CDB_E_INVALID_ARG;
                    }
                    if (proc_expect(pc, CDB_TOK_IDENT, "Expected column name", &ntok) != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    elen = encode_string_val(ntok.start, (size_t)ntok.len, enc, sizeof(enc));
                    if (elen == 0u) {
                        proc_set_err(pc, "Column name too long");
                        return CDB_E_INVALID_ARG;
                    }
                    if (pc->next_reg >= CDB_PROC_MAX_REGISTERS) {
                        proc_set_err(pc, "INSERT exceeds register budget");
                        return CDB_E_INVALID_ARG;
                    }
                    r_name = proc_alloc_temp_reg(pc);
                    cdb_proc_write_load_const(pw, r_name, enc, elen);
                    cols_args[1u + 2u * ncols] = r_name;
                    ncols++;
                    if (proc_match(pc, CDB_TOK_COMMA, NULL))
                        continue;
                    break;
                }
                if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                    return CDB_E_INVALID_ARG;
                if (!proc_match_str(pc, "VALUES")) {
                    proc_set_err(pc, "Expected VALUES");
                    return CDB_E_INVALID_ARG;
                }
                if (proc_expect(pc, CDB_TOK_LPAREN, "Expected '('", NULL) != CDB_OK)
                    return CDB_E_INVALID_ARG;
                for (;;) {
                    uint8_t r_val;
                    if (nvals >= ncols) {
                        proc_set_err(pc, "VALUES count exceeds columns");
                        return CDB_E_INVALID_ARG;
                    }
                    if (pc->next_reg >= CDB_PROC_MAX_REGISTERS) {
                        proc_set_err(pc, "INSERT exceeds register budget");
                        return CDB_E_INVALID_ARG;
                    }
                    r_val = proc_alloc_temp_reg(pc);
                    if (proc_require_val(pc, pw, r_val, "Expected value") != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    cols_args[2u + 2u * nvals] = r_val;
                    nvals++;
                    if (proc_match(pc, CDB_TOK_COMMA, NULL))
                        continue;
                    break;
                }
                if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                    return CDB_E_INVALID_ARG;
                if (nvals != ncols) {
                    proc_set_err(pc, "VALUES count does not match columns");
                    return CDB_E_INVALID_ARG;
                }
                cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TABLE_INSERT_COLS,
                                                (uint8_t)(1u + 2u * ncols), cols_args);
                pc->next_reg = base_reg;
                return CDB_OK;
            }
            proc_match_str(pc, "VALUES");
            if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
                if (proc_require_val(pc, pw, r_data, "Expected row/document") != CDB_OK)
                    return CDB_E_INVALID_ARG;
                if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                    proc_parse_val_to_reg(pc, pw, r_sum);
                    argc = 3;
                }
                if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                    return CDB_E_INVALID_ARG;
            } else {
                if (proc_require_val(pc, pw, r_data, "Expected row/document") != CDB_OK)
                    return CDB_E_INVALID_ARG;
            }
        }
        m_args[0] = r_store;
        m_args[1] = r_data;
        m_args[2] = r_sum;
        cdb_proc_write_call_mutation_ex(pw, out_reg, mut_op, argc, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* UPDATE / update(...) */
    if (cdb_token_equals_ci(&tok, "update")
        || (tok.kind == CDB_TOK_KW_UPDATE && cdb_token_equals_ci(&tok, "UPDATE"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "TABLE");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_entry = proc_alloc_temp_reg(pc);
        uint8_t r_data = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_data, "Expected update data") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "SET");
            if (proc_require_val(pc, pw, r_data, "Expected update data after SET") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "WHERE");
            proc_match_str(pc, "ID");
            proc_match_str(pc, "ENTRY");
            proc_match(pc, CDB_TOK_EQ, NULL);
            if (proc_require_val(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_entry;
        m_args[2] = r_data;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_TABLE_UPDATE, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* PATCH / patch(...) */
    if (cdb_token_equals_ci(&tok, "patch")
        || (tok.kind == CDB_TOK_KW_PATCH && cdb_token_equals_ci(&tok, "PATCH"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "DOCUMENT");
        proc_match_str(pc, "DOC");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_entry = proc_alloc_temp_reg(pc);
        uint8_t r_data = proc_alloc_temp_reg(pc);
        uint8_t m_args[3];

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_data, "Expected patch data") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_require_val(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "WITH");
            if (proc_require_val(pc, pw, r_data, "Expected patch data") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_entry;
        m_args[2] = r_data;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_DOC_PATCH, 3, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* REPLACE / replace(...) */
    if (cdb_token_equals_ci(&tok, "replace")
        || (tok.kind == CDB_TOK_KW_REPLACE && cdb_token_equals_ci(&tok, "REPLACE"))) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "DOCUMENT");
        proc_match_str(pc, "DOC");
        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_entry = proc_alloc_temp_reg(pc);
        uint8_t r_data = proc_alloc_temp_reg(pc);
        uint8_t r_sum = proc_alloc_temp_reg(pc);
        uint8_t m_args[4];
        uint8_t argc = 3;

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_data, "Expected replacement document") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match(pc, CDB_TOK_COMMA, NULL)) {
                proc_parse_arg(pc, pw, r_sum);
                argc = 4;
            }
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_require_val(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "WITH");
            if (proc_require_val(pc, pw, r_data, "Expected replacement document") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_match_str(pc, "SUMMARY")) {
                proc_parse_val_to_reg(pc, pw, r_sum);
                argc = 4;
            }
        }
        m_args[0] = r_store;
        m_args[1] = r_entry;
        m_args[2] = r_data;
        m_args[3] = r_sum;
        cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_DOC_REPLACE, argc, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* DELETE / delete(...) */
    if (cdb_token_equals_ci(&tok, "delete")
        || (tok.kind == CDB_TOK_KW_DELETE && cdb_token_equals_ci(&tok, "DELETE"))) {
        uint8_t mut_op = CDB_MUT_DOC_DELETE;
        cdb_lexer_next(&pc->lex, &tok);
        proc_match_str(pc, "FROM");
        if (proc_match_str(pc, "TABLE"))
            mut_op = CDB_MUT_TABLE_DELETE;
        else if (proc_match_str(pc, "VECTORS") || proc_match_str(pc, "VECTOR"))
            mut_op = CDB_MUT_VEC_DELETE;

        uint8_t r_store = proc_alloc_temp_reg(pc);
        uint8_t r_entry = proc_alloc_temp_reg(pc);
        uint8_t m_args[2];

        if (proc_match(pc, CDB_TOK_LPAREN, NULL)) {
            if (proc_require_arg(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match(pc, CDB_TOK_COMMA, NULL);
            if (proc_require_arg(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
            if (proc_expect(pc, CDB_TOK_RPAREN, "Expected ')'", NULL) != CDB_OK)
                return CDB_E_INVALID_ARG;
        } else {
            if (proc_require_val(pc, pw, r_store, "Expected store") != CDB_OK)
                return CDB_E_INVALID_ARG;
            proc_match_str(pc, "WHERE");
            proc_match_str(pc, "ID");
            proc_match_str(pc, "ENTRY");
            proc_match(pc, CDB_TOK_EQ, NULL);
            if (proc_require_val(pc, pw, r_entry, "Expected entry id") != CDB_OK)
                return CDB_E_INVALID_ARG;
        }
        m_args[0] = r_store;
        m_args[1] = r_entry;
        cdb_proc_write_call_mutation_ex(pw, out_reg, mut_op, 2, m_args);
        pc->next_reg = base_reg;
        return CDB_OK;
    }

    /* Piped Flux source expressions: yield(...) | into(...) */
    if (cdb_token_equals_ci(&tok, "yield")) {
        cdb_lexer_next(&pc->lex, &tok);
        proc_expect(pc, CDB_TOK_LPAREN, "Expected '(' after yield", NULL);
        uint8_t r_val = proc_alloc_temp_reg(pc);
        if (proc_require_arg(pc, pw, r_val, "Expected yield value") != CDB_OK)
            return CDB_E_INVALID_ARG;
        proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after yield argument", NULL);

        if (proc_match(pc, CDB_TOK_PIPE, NULL) || proc_match(pc, CDB_TOK_PIPE_FWD, NULL)) {
            cdb_token sink_tok;
            if (cdb_lexer_next(&pc->lex, &sink_tok) == CDB_OK) {
                if (cdb_token_equals_ci(&sink_tok, "into") || sink_tok.kind == CDB_TOK_KW_INTO) {
                    proc_expect(pc, CDB_TOK_LPAREN, "Expected '(' after into", NULL);
                    uint8_t r_store = proc_alloc_temp_reg(pc);
                    if (proc_require_arg(pc, pw, r_store, "Expected into store") != CDB_OK)
                        return CDB_E_INVALID_ARG;
                    proc_expect(pc, CDB_TOK_RPAREN, "Expected ')' after into argument", NULL);

                    uint8_t m_args[2];
                    m_args[0] = r_store;
                    m_args[1] = r_val;
                    cdb_proc_write_call_mutation_ex(pw, out_reg, CDB_MUT_DOC_INSERT, 2, m_args);
                    pc->next_reg = base_reg;
                    return CDB_OK;
                }
            }
        }
    }

    /* No statement matched: reject the unrecognized/malformed token (fail closed)
     * instead of silently skipping it and reporting success (CWE-20). */
    {
        cdb_token bad;
        int have = (cdb_lexer_peek(&pc->lex, &bad) == CDB_OK);
        if (pc->err) {
            pc->err->line = have ? bad.line : pc->lex.line;
            pc->err->col = have ? bad.col : pc->lex.col;
            snprintf(pc->err->msg, sizeof(pc->err->msg), "%s",
                     "Unrecognized or malformed statement");
        }
    }
    return CDB_E_INVALID_ARG;
}

cdb_status cdb_compile_proc(const char *src, size_t len, cdb_catalog *cat, uint8_t *bc_buf,
                            size_t bc_cap, size_t *out_bc_len, cdb_compile_error *err)
{
    if (!src || !bc_buf || bc_cap == 0)
        return CDB_E_INVALID_ARG;

    proc_compiler pc;
    memset(&pc, 0, sizeof(pc));
    cdb_lexer_init(&pc.lex, src, len);
    pc.cat = cat;
    pc.err = err;
    pc.next_reg = 0;

    cdb_proc_writer pw;
    cdb_proc_writer_init(&pw, bc_buf, bc_cap, 64, 8);

    /* Optional PROCEDURE name(...) */
    cdb_token tok;
    if (proc_match(&pc, CDB_TOK_KW_PROCEDURE, NULL)) {
        if (cdb_lexer_next(&pc.lex, &tok) != CDB_OK)
            return CDB_E_INVALID_ARG;
        if (proc_match(&pc, CDB_TOK_LPAREN, NULL)) {
            while (!proc_match(&pc, CDB_TOK_RPAREN, NULL)) {
                cdb_token ptok;
                if (cdb_lexer_next(&pc.lex, &ptok) != CDB_OK)
                    return CDB_E_INVALID_ARG;
                proc_match(&pc, CDB_TOK_COMMA, NULL);
            }
        }
    }

    /* Optional BEGIN ... END */
    proc_match(&pc, CDB_TOK_KW_BEGIN, NULL);
    proc_match(&pc, CDB_TOK_KW_TRANSACTION, NULL);
    proc_match(&pc, CDB_TOK_KW_TX, NULL);

    while (cdb_lexer_peek(&pc.lex, &tok) == CDB_OK && tok.kind != CDB_TOK_EOF) {
        if (tok.kind == CDB_TOK_KW_END || tok.kind == CDB_TOK_KW_COMMIT) {
            cdb_lexer_next(&pc.lex, &tok);
            proc_match(&pc, CDB_TOK_KW_TRANSACTION, NULL);
            proc_match(&pc, CDB_TOK_KW_TX, NULL);
            proc_match(&pc, CDB_TOK_SEMICOLON, NULL);
            break;
        }

        if (tok.kind == CDB_TOK_SEMICOLON) {
            cdb_lexer_next(&pc.lex, &tok);
            continue;
        }

        cdb_status st = proc_compile_statement(&pc, &pw);
        if (st != CDB_OK) {
            return st;
        }
        proc_match(&pc, CDB_TOK_SEMICOLON, NULL);
    }

    cdb_proc_write_halt(&pw);
    {
        /* Propagate any writer failure (e.g. the output buffer was too small):
         * reporting CDB_OK while the emitted bytecode is truncated would hand the
         * caller an invalid program (fail-open). */
        cdb_status fin = cdb_proc_writer_finish(&pw);
        if (fin != CDB_OK)
            return fin;
    }

    size_t bclen = cdb_proc_writer_len(&pw);
    if (out_bc_len)
        *out_bc_len = bclen;
    return CDB_OK;
}
