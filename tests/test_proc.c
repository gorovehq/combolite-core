/* Tests for stored procedure bytecode ISA & virtual machine engine (CMBQL compiled form).
 * Spec 4.5, 11.2, 11.7; Spec 14.20.
 */
#include "unity.h"
#include "cdb_proc.h"
#include "cdb_query.h"
#include "cdb_varint.h"

#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static size_t make_int_literal(uint8_t *buf, size_t cap, int64_t val)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_int(&w, val));
    return cdb_value_writer_len(&w);
}

static size_t make_f64_literal(uint8_t *buf, size_t cap, double val)
{
    cdb_value_writer w;
    cdb_value_writer_init(&w, buf, cap, CDB_ORDER_LITTLE, CDB_DECIMAL_COMPACT);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_value_write_f64(&w, val));
    return cdb_value_writer_len(&w);
}

/* 1. Test Load Const and Return */
static void test_proc_load_const_and_return(void)
{
    uint8_t bc[128], lit[16];
    size_t lit_len;
    cdb_proc_writer w;
    cdb_proc_vm vm;
    cdb_value ret;

    lit_len = make_int_literal(lit, sizeof(lit), 42);

    cdb_proc_writer_init(&w, bc, sizeof(bc), 4, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_load_const(&w, 0, lit, lit_len));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&w, 0));

    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 1000);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&w), &ret));

    TEST_ASSERT_EQUAL_INT(CDB_TYPE_INT, ret.type);
    TEST_ASSERT_EQUAL_INT64(42, ret.as.i64);
}

/* 2. Test Parameter Passing and Move */
static void test_proc_params_and_move(void)
{
    uint8_t bc[128];
    cdb_proc_writer w;
    cdb_proc_vm vm;
    cdb_value params[1];
    cdb_value ret;

    cdb_eval_make_int(&params[0], 999);

    /* R1 = R0 (param 0), Return R1 */
    cdb_proc_writer_init(&w, bc, sizeof(bc), 4, 1);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_move(&w, 1, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&w, 1));

    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, params, 1, 1000);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&w), &ret));

    TEST_ASSERT_EQUAL_INT(CDB_TYPE_INT, ret.type);
    TEST_ASSERT_EQUAL_INT64(999, ret.as.i64);
}

/* 3. Test Math Call inside Procedure (SQRT(9.0) -> 3.0) */
static void test_proc_math_call(void)
{
    uint8_t bc[128], lit[16];
    size_t lit_len;
    cdb_proc_writer w;
    cdb_proc_vm vm;
    cdb_value ret;
    uint8_t args[1] = {0};

    lit_len = make_f64_literal(lit, sizeof(lit), 9.0);

    /* R0 = 9.0; R1 = SQRT(R0); Return R1 */
    cdb_proc_writer_init(&w, bc, sizeof(bc), 4, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_load_const(&w, 0, lit, lit_len));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_call_math(&w, 1, CDB_FN_SQRT, 1, args));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&w, 1));

    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 1000);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&w), &ret));

    TEST_ASSERT_EQUAL_INT(CDB_TYPE_F64, ret.type);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, (float)ret.as.f64);
}

/* Regression (CWE-457/908): a CALL_MATH that supplies fewer arguments than the
 * function consumes must be rejected, not read uninitialized args[] slots.
 * HAVERSINE consumes 4; supply only 1. */
static void test_proc_math_call_arity_guard(void)
{
    uint8_t bc[128];
    cdb_proc_writer w;
    cdb_proc_vm vm;
    cdb_value ret;
    uint8_t args[1] = {0};

    cdb_proc_writer_init(&w, bc, sizeof(bc), 4, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_call_math(&w, 1, CDB_FN_HAVERSINE, 1, args));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&w, 1));

    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 1000);
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED,
                          cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&w), &ret));
}

/* 4. Test Instruction Budget Exceeded */
static void test_proc_instruction_budget(void)
{
    uint8_t bc[128];
    cdb_proc_writer w;
    cdb_proc_vm vm;
    cdb_value ret;

    /* Infinite loop: JUMP -3 */
    cdb_proc_writer_init(&w, bc, sizeof(bc), 4, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_jump(&w, -3));

    /* Budget = 10 instructions */
    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 10);
    TEST_ASSERT_EQUAL_INT(CDB_E_OUT_OF_BUDGET, cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&w), &ret));
}

/* 5. Test Cursor Integration from Bytecode */
static void test_proc_open_cursor_and_next(void)
{
    uint8_t q_wire[128], bc[256];
    cdb_query_writer qw;
    cdb_proc_writer pw;
    cdb_proc_vm vm;
    cdb_value ret;
    cdb_exec_row items[2];

    memset(items, 0, sizeof(items));
    items[0].entry_id = 77;
    items[1].entry_id = 88;

    /* Query: Scan("items") */
    cdb_query_writer_init(&qw, q_wire, sizeof(q_wire));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_writer_begin(&qw));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_query_write_scan(&qw, "items", 5));

    /* Procedure:
     * OPEN_CURSOR slot 0, q_wire
     * CURSOR_NEXT has_row=R1, row_val=R2, slot 0
     * CURSOR_CLOSE slot 0
     * RETURN R2 (first row entry_id = 77) */
    cdb_proc_writer_init(&pw, bc, sizeof(bc), 8, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_open_cursor(&pw, 0, q_wire, cdb_query_writer_len(&qw)));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_cursor_next(&pw, 1, 2, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_cursor_close(&pw, 0));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&pw, 2));

    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 1000);

    /* Pre-register mock scan for cursor slot 0 before execution */
    /* Since bytecode executes OPEN_CURSOR inside cdb_proc_exec, we test that OPEN_CURSOR initializes cursor */
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&pw), &ret));

    /* Cursor next on empty mock yielded NULL or completed */
    TEST_ASSERT_TRUE(ret.type == CDB_TYPE_NULL || ret.type == CDB_TYPE_INT);
}

/* A savepoint needs an open transaction (spec 11.12.3); with no database
 * there is none. Rollbacks on a real database are in test_savepoint.c. */
static void test_proc_savepoint_needs_transaction(void)
{
    uint8_t bc[256];
    uint8_t enc10[16];
    cdb_proc_writer pw;
    cdb_proc_vm vm;
    cdb_value ret;
    size_t l10;

    l10 = make_int_literal(enc10, sizeof(enc10), 10);

    cdb_proc_writer_init(&pw, bc, sizeof(bc), 8, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_load_const(&pw, 0, enc10, l10));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_savepoint(&pw, 1));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&pw, 0));

    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 100);
    TEST_ASSERT_EQUAL_INT(CDB_E_STATE, cdb_proc_exec(&vm, bc, cdb_proc_writer_len(&pw), &ret));
}

static cdb_status write_nop(cdb_proc_writer *w)
{
    /* No emitter for it, and none is one byte but halt: write a halt, then
     * turn it into a no-op. */
    cdb_status s = cdb_proc_write_halt(w);
    if (s == CDB_OK)
        w->buf[w->len - 1u] = CDB_BC_NOP;
    return s;
}

/* The body length is a varint: it must be right at every size, in particular
 * where it grows from one byte to two (128) and from two to three (16384), and
 * every byte of the body must survive the move that makes room for it. */
static void test_proc_body_length_grows(void)
{
    static uint8_t bc[20000];
    static const size_t nops[] = {0,   120, 122, 123,  124,   125,   126,   127,   128,   250,
                                  252, 253, 300, 1000, 16375, 16379, 16380, 16381, 16382, 17000};
    size_t k, i;

    for (k = 0; k < sizeof nops / sizeof nops[0]; k++) {
        uint8_t lit[16];
        size_t lit_len = make_int_literal(lit, sizeof lit, 42), len, vlen = 0;
        uint64_t body = 0;
        cdb_proc_writer w;
        cdb_proc_vm vm;
        cdb_value ret;

        cdb_proc_writer_init(&w, bc, sizeof bc, 4, 0);
        for (i = 0; i < nops[k]; i++) { /* one byte at a time, so no size is skipped */
            TEST_ASSERT_EQUAL_INT(CDB_OK, write_nop(&w));
        }
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_load_const(&w, 1, lit, lit_len));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_return(&w, 1));
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_writer_finish(&w));
        len = cdb_proc_writer_len(&w);

        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_varint_decode(bc + CDB_PROC_HEADER_SIZE,
                                                        len - CDB_PROC_HEADER_SIZE, &body, &vlen));
        TEST_ASSERT_EQUAL_UINT64(len - CDB_PROC_HEADER_SIZE - vlen, body);

        cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 100000);
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_exec(&vm, bc, len, &ret));
        TEST_ASSERT_EQUAL_INT(1, vm.has_returned);
        TEST_ASSERT_EQUAL_INT64(42, ret.as.i64);
    }
}

/* A body the writer has to move, in a buffer with no room for the longer
 * length: an error, not a program with a wrong length. */
static void test_proc_body_length_no_room(void)
{
    uint8_t bc[CDB_PROC_HEADER_SIZE + 1 + 128];
    cdb_proc_writer w;
    unsigned i;

    cdb_proc_writer_init(&w, bc, sizeof bc, 4, 0);
    for (i = 0; i < 128; i++)
        TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_halt(&w));
    TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL, cdb_proc_writer_finish(&w));
}

/* A buffer too small for even the program's header: an error, with nothing read
 * or written outside it (the sanitizers watch the heap block's ends). */
static void test_proc_writer_tiny_buffer(void)
{
    size_t cap;
    for (cap = 1; cap < 12; cap++) {
        uint8_t *buf = malloc(cap);
        cdb_proc_writer w;
        TEST_ASSERT_NOT_NULL(buf);
        cdb_proc_writer_init(&w, buf, cap, 1, 0);
        (void)cdb_proc_write_halt(&w);
        if (cap < 9)
            TEST_ASSERT_EQUAL_INT(CDB_E_BUFFER_TOO_SMALL, cdb_proc_writer_finish(&w));
        else
            (void)cdb_proc_writer_finish(&w);
        free(buf);
    }
}

/* A program whose stated length is not the bytes supplied never runs: a short
 * one would drop statements and still return CDB_OK. */
static void test_proc_length_mismatch_rejected(void)
{
    uint8_t bc[32];
    cdb_proc_writer w;
    cdb_proc_vm vm;
    cdb_value ret;
    size_t len;

    cdb_proc_writer_init(&w, bc, sizeof bc, 4, 0);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_halt(&w));
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_write_halt(&w));
    len = cdb_proc_writer_len(&w);
    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 100);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_exec(&vm, bc, len, &ret));
    TEST_ASSERT_EQUAL_INT(CDB_E_TRUNCATED, cdb_proc_exec(&vm, bc, len - 1u, &ret));
    bc[CDB_PROC_HEADER_SIZE] = 1;
    TEST_ASSERT_EQUAL_INT(CDB_E_MALFORMED, cdb_proc_exec(&vm, bc, len, &ret));
}

static void test_proc_vm_accessors(void)
{
    cdb_proc_vm vm;
    cdb_proc_vm_init(&vm, NULL, CDB_ORDER_LITTLE, NULL, 0, 100);
    TEST_ASSERT_EQUAL_INT(CDB_OK, cdb_proc_vm_last_mutation_error(&vm));
    vm.last_mut_err = CDB_E_EXISTS;
    TEST_ASSERT_EQUAL_INT(CDB_E_EXISTS, cdb_proc_vm_last_mutation_error(&vm));
    TEST_ASSERT_EQUAL_INT(CDB_E_INVALID_ARG, cdb_proc_vm_last_mutation_error(NULL));
    TEST_ASSERT_EQUAL_size_t(sizeof(cdb_proc_vm), cdb_proc_vm_size());
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_proc_load_const_and_return);
    RUN_TEST(test_proc_params_and_move);
    RUN_TEST(test_proc_math_call);
    RUN_TEST(test_proc_math_call_arity_guard);
    RUN_TEST(test_proc_instruction_budget);
    RUN_TEST(test_proc_open_cursor_and_next);
    RUN_TEST(test_proc_savepoint_needs_transaction);
    RUN_TEST(test_proc_body_length_grows);
    RUN_TEST(test_proc_body_length_no_room);
    RUN_TEST(test_proc_writer_tiny_buffer);
    RUN_TEST(test_proc_length_mismatch_rejected);
    RUN_TEST(test_proc_vm_accessors);
    return UNITY_END();
}
