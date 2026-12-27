#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

enum type_kinds { TK_INTEGER = 0x0000, TK_FLOAT = 0x0001, TK_UNKNOWN = 0xffff };

struct type_descriptor {
    uint16_t type_kind;
    uint16_t type_info;
    char type_name[1];
};

struct source_location {
    char *filename;
    uint32_t line;
    uint32_t column;
};

struct overflow_data {
    struct source_location loc;
    struct type_descriptor *type;
};

struct shift_out_of_bounds_data {
    struct source_location loc;
    struct type_descriptor *lhs_type;
    struct type_descriptor *rhs_type;
};

struct out_of_bounds_data {
    struct source_location loc;
    struct type_descriptor *array_type;
    struct type_descriptor *index_type;
};

struct non_null_return_data {
    struct source_location attr_loc;
};

struct type_mismatch_data {
    struct source_location loc;
    struct type_descriptor *type;
    unsigned char log_alignment;
    unsigned char type_check_kind;
};

struct vla_bound_data {
    struct source_location loc;
    struct type_descriptor *type;
};

struct invalid_value_data {
    struct source_location loc;
    struct type_descriptor *type;
};

struct unreachable_data {
    struct source_location loc;
};

struct nonnull_arg_data {
    struct source_location loc;
};

static const char *type_check_kinds[] = {"load of",
                                         "store to",
                                         "reference binding to",
                                         "member access within",
                                         "member call on",
                                         "constructor call on",
                                         "downcast of",
                                         "downcast of",
                                         "upcast of",
                                         "cast to virtual base of",
                                         "_Nonnull binding to",
                                         "Pointer overflow at",
                                        };

typedef enum {
    add_overflow = 0,
    sub_overflow,
    mul_overflow,
    divrem_overflow,
    negate_overflow,
    shift_out_of_bounds,
    out_of_bounds,
    nonnull_return,
    type_mismatch_v1,
    vla_bound_not_positive,
    load_invalid_value,
    builtin_unreachable,
    nonnull_arg,
    pointer_overflow,
} ubsan_type_names;

static const char *ubsan_type_strs[] = {
    "add_overflow:",       "sub_overflow:",
    "mul_overflow:",       "divrem_overflow:",
    "negate_overflow:",    "shift_out_of_bounds:",
    "out_of_bounds:",      "nonnull_return:",
    "type_mismatch_v1:",   "vla_bound_not_positive:",
    "load_invalid_value:", "builtin_unreachable:",
    "nonnull_arg:", "pointer_overflow:"
};

static void handle_lhs_rhs_funcs(struct source_location *loc, uintptr_t lhs,
                                 uintptr_t rhs, ubsan_type_names t) {
    char conv_str[32];

    DEBUG_PRINT(ubsan_type_strs[t]);
    if (loc != NULL) {
        DEBUG_PRINT(loc->filename != NULL ? loc->filename : "<unknown>");
        DEBUG_PRINT(":");
        DEBUG_PRINT(ltoa((long long)loc->line, conv_str, 10));
        DEBUG_PRINT(":");
        DEBUG_PRINT(ltoa((long long)loc->column, conv_str, 10));
    } else {
        DEBUG_PRINT("<unknown>");
    }

    if (t == out_of_bounds) {
        DEBUG_PRINT("\r\nOut of bounds value:0x");
    } else if (t == type_mismatch_v1) {
        DEBUG_PRINT("\r\nType mismatch value:0x");
    } else {
        DEBUG_PRINT("\r\nlhs:0x");
    }
    DEBUG_PRINT(ltoa((long long)(uint64_t)lhs, conv_str, 16));
    DEBUG_PRINT(" rhs:0x");
    DEBUG_PRINT(ltoa((long long)(uint64_t)rhs, conv_str, 16));

    DEBUG_PRINT("\r\n");
    PANIC("ubsan_triggered");
}

void WEAK __ubsan_handle_add_overflow(struct overflow_data *data, uintptr_t lhs,
                                      uintptr_t rhs) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, lhs, rhs,
                         add_overflow);
}

void WEAK __ubsan_handle_sub_overflow(struct overflow_data *data, uintptr_t lhs,
                                      uintptr_t rhs) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, lhs, rhs,
                         sub_overflow);
}

void WEAK __ubsan_handle_pointer_overflow(struct overflow_data *data, uintptr_t lhs,
        uintptr_t rhs) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, lhs, rhs,
                         pointer_overflow);
}

void WEAK __ubsan_handle_mul_overflow(struct overflow_data *data, uintptr_t lhs,
                                      uintptr_t rhs) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, lhs, rhs,
                         mul_overflow);
}

void WEAK __ubsan_handle_divrem_overflow(struct overflow_data *data,
        uintptr_t lhs, uintptr_t rhs) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, lhs, rhs,
                         divrem_overflow);
}

void WEAK __ubsan_handle_negate_overflow(struct overflow_data *data,
        uintptr_t old) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, old, 0,
                         negate_overflow);
}

void WEAK __ubsan_handle_shift_out_of_bounds(
    struct shift_out_of_bounds_data *data, uintptr_t lhs, uintptr_t rhs) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, lhs, rhs,
                         shift_out_of_bounds);
}

void WEAK __ubsan_handle_out_of_bounds(struct out_of_bounds_data *data,
                                       uintptr_t index) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, index, 0,
                         out_of_bounds);
}

void WEAK __ubsan_handle_nonnull_return(struct non_null_return_data *data,
                                        struct source_location *loc) {
    if (loc == NULL && data != NULL)
        loc = &data->attr_loc;
    handle_lhs_rhs_funcs(loc, 0, 0, nonnull_return);
}

void WEAK __ubsan_handle_type_mismatch_v1(struct type_mismatch_data *data,
        uintptr_t ptr) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, ptr, 0,
                         type_mismatch_v1);
}

void WEAK __ubsan_handle_vla_bound_not_positive(struct vla_bound_data *data,
        uintptr_t bound) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, bound, 0,
                         vla_bound_not_positive);
}

void WEAK __ubsan_handle_load_invalid_value(struct invalid_value_data *data,
        uintptr_t val) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, val, 0,
                         load_invalid_value);
}

void WEAK __ubsan_handle_builtin_unreachable(struct unreachable_data *data) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, 0, 0,
                         builtin_unreachable);
}

void WEAK __ubsan_handle_nonnull_arg(struct nonnull_arg_data *data) {
    handle_lhs_rhs_funcs(data != NULL ? &data->loc : NULL, 0, 0, nonnull_arg);
}