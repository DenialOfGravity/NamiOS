/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/* Shared between air_to_nir.c and air_intrinsics.c. */

#ifndef AIR_PRIVATE_H
#define AIR_PRIVATE_H

#include "air_module.h"
#include "nir_air.h"

#include "nir.h"
#include "nir_builder.h"

/* Where a pointer points. AIR's address spaces say which kind of memory;
 * which buffer, and the byte offset into it, the translator tracks itself
 * (components/metal/docs/air.md section 3): no pointer in the corpus is ever stored to
 * memory or cast to an integer, so a pointer never has to become a number.
 */
enum air_ptr_class {
   AIR_PTR_NONE,
   AIR_PTR_UBO,           /* a constant buffer: .binding is its index */
   AIR_PTR_SSBO,          /* a device buffer */
   AIR_PTR_SHARED,        /* threadgroup memory */
   AIR_PTR_SCRATCH,       /* an alloca, or a program-scope variable */
   AIR_PTR_CONSTANT_DATA, /* a constant global: nir->constant_data */
   AIR_PTR_FUNCTION_CONSTANT, /* a function constant: .binding is its index */
   AIR_PTR_TEXTURE,       /* a texture handle; offset unused */
   AIR_PTR_SAMPLER,       /* a sampler handle */

   /* An ARGUMENT BUFFER (`air.indirect_buffer`): .binding is the set's number
    * in air_ctx.argbufs and .offset the byte offset into it. Nothing is ever
    * loaded from such a pointer as a value -- a load through it RESOLVES to
    * the member that byte offset names (argbuf_load), which is the whole of
    * why argument buffers need no addresses here.
    */
   AIR_PTR_ARGBUF,

   /* A LOCAL, OR A READ-ONLY GLOBAL, THAT HOLDS A POINTER -- kept as a
    * translation-time slot and not as memory, because a pointer in this
    * frontend is a resolution and has no bytes to put anywhere. .binding is
    * the slot's number in air_ctx.slots, and a slot holds a whole air_val, so
    * what comes back out of one may itself be a texture or a sampler.
    *
    * Only a whole load or store at offset 0 reaches a slot. That is not a
    * simplification: the two shapes this exists for are `alloca ptr
    * addrspace(2)` followed by a store of a sampler argument, and
    * `constant %"struct.metal::sampler" { ptr addrspace(2) @__air_sampler_state }`
    * read through a getelementptr whose every index is zero -- and offset 0 of
    * a struct is offset 0 of its first member, transitively, which is the only
    * byte arithmetic a tree of values can answer. Anything else is refused by
    * name rather than resolved to whichever member the offset happened to land
    * on (air_to_nir.c, slot_at_zero).
    */
   AIR_PTR_SLOT,

   /* A VISIBLE FUNCTION TABLE (`air.visible_function_table`, GPU-55 G1.2):
    * backed by a read-only UBO of 32-bit function IDs at .binding (the Metal
    * buffer index from air.location_index). Slot 0 means unset/null; 1..N name
    * linked visible functions in options->linked order.
    */
   AIR_PTR_VFT,

   /* A FUNCTION POINTER loaded out of a visible function table by
    * `air.get_function_pointer_visible_function_table(table, idx)`: .offset
    * holds the 32-bit function ID (0 = null, 1..N = linked function index + 1),
    * .binding records the source VFT binding.
    */
   AIR_PTR_FN_ID,

   /* (GPU-55 G3.9) A static module function pointer passed as an argument
    * (e.g. CoreRE C++ lighting functor callback): .binding is the index in
    * c->m->functions[]. */
   AIR_PTR_STATIC_FN,

   /* (GPU-55 G3.11) A pull-model fragment interpolant input (`interpolant<T>`):
    * .binding is the index in c->interp_vars[]. */
   AIR_PTR_INTERPOLANT,
};

struct air_ptr {
   enum air_ptr_class class;
   unsigned binding;
   bool is_image;                    /* a texture the shader writes: an image, not a view */
   bool is_bindless;                 /* (GPU-55 G2.6) AIR_PTR_TEXTURE: binding=desc_set, offset=32-bit slot index */
   uint16_t tex_array_count;         /* (GPU-55 G2.6) Direct texture array pointer span (>1) before load/index */
   nir_def *offset;                  /* bytes (or bindless slot index when is_bindless), 32-bit; NULL means zero */
   const struct air_type *pointee;   /* for sizes, and for loads without a type */
   nir_def *is_null;                 /* a carried phi one of whose operands is `null`: true when
                                      * that one was taken (resolve_pointer_phi); NULL: never null */
};

static inline uint8_t
air_bindless_sampler_set(gl_shader_stage stage)
{
   return stage == MESA_SHADER_VERTEX ? 3 : 0;
}

static inline uint8_t
air_bindless_max_sets(gl_shader_stage stage)
{
   if (stage == MESA_SHADER_COMPUTE) return 5;
   if (stage == MESA_SHADER_FRAGMENT) return 3;
   if (stage == MESA_SHADER_VERTEX) return 2;
   return 0;
}

enum air_val_kind {
   AIR_VAL_NONE,
   AIR_VAL_SSA,   /* a scalar or vector */
   AIR_VAL_AGG,   /* a struct or array, as a tree of values */
   AIR_VAL_PTR,

   /* A POINTER as a value rather than a resolution. air_ptr is *(where, byte
    * offset)* decided while translating, which is what lets this frontend emit
    * load_ubo at Metal's own index with no descriptor indirection; a pointer
    * CHOSEN at run time has no such resolution, so the choice itself is kept
    * and made where the pointer is used. A pointer STORED to memory is the
    * other half of the same problem and has no form here at all -- see
    * components/metal/docs/air.md section 3 for what that costs.
    */

   /* `select i1 %c, ptr %a, ptr %b`: .def is the condition and .elems[0..1]
    * are the two pointers. A LOAD through it loads BOTH and selects the
    * values, which is the only form NIR has; that is why it leaves a note.
    */
   AIR_VAL_PTR_SELECT,

   /* (GPU-55 G3.9) A mutable scalar/vector field inside an AIR_PTR_SLOT local
    * struct, backed by a nir_var_function_temp variable so multi-block callees,
    * conditional branches, and loops update and read it with exact SSA semantics. */
   AIR_VAL_VAR,
};

struct air_val {
   enum air_val_kind kind;
   nir_def *def;
   nir_variable *var;
   struct air_ptr ptr;
   unsigned num_elems;
   struct air_val **elems;
};

/* One member of an argument buffer, as `air.struct_type_info` declares it and
 * the module's own struct type confirms it.
 *
 * Keyed on `offset` and not on the member number, which is what makes the
 * three shapes SPIRV-Cross emits one case: a buffer member is the pointer
 * itself, while a texture or sampler member is a one-field
 * `metal::texture2d` / `metal::sampler` wrapper whose field sits at byte 0 of
 * it -- so the extra `getelementptr` into the wrapper adds nothing to the
 * offset and resolves by the same lookup (components/metal/docs/air.md section 8.2).
 */
struct air_argbuf_member {
   uint64_t offset;        /* bytes from the start of the set: the KEY */
   enum air_resource_kind kind;
   unsigned metal_id;      /* the member's own air.location_index: Metal's [[id(n)]] */
   unsigned index;         /* the flat per-kind index this frontend allocated */

   /* A buffer member: 1 device, 2 constant. The metadata does not say -- not
    * one of the 82 048 members of Resident Evil 4's 7 857 argument buffers
    * carries `air.address_space` -- so this comes from the module's own struct
    * type, and every load through the member checks the pointer it loads
    * against it (argbuf_load). 0 for a texture or a sampler.
    */
   unsigned addrspace;
   bool read, write;
   const char *name, *type_name;
   const struct air_md *node;   /* the member's own air.indirect_argument descriptor */

   /* An `air.indirect_constant` member: SIZE bytes of a number in the set
    * itself (Metal's constantDataAtIndex:), no descriptor and no binding of
    * its own -- a load of it reads the set, bound whole (air_argbuf.data_index). */
   bool data;
   bool is_vft;            /* an `air.visible_function_table` member: AIR_PTR_VFT on load */
   bool is_nested_argbuf;  /* (GPU-55 G3.3) an `air.indirect_buffer` member: AIR_PTR_ARGBUF on load */
   unsigned nested_argbuf; /* index into air_ctx.argbufs[] when is_nested_argbuf */
   unsigned size;
};

struct air_argbuf {
   unsigned metal_index;   /* the root SET's own Metal [[buffer(n)]] */
   unsigned size;          /* air.buffer_size when fixed, else 0 */
   unsigned elem_size;     /* air.arg_type_size: element stride for arrays of argument buffers */
   unsigned param;         /* the entry point's parameter the root set arrives as */
   const char *name, *type_name;
   unsigned num_members;
   struct air_argbuf_member *members;
   /* the constant-buffer binding the set itself is read through when it has
    * `air.indirect_constant` members (has_data), allocated with the members */
   bool has_data;
   bool data_bound;        /* data_index allocated (at the first number read) */
   bool device;            /* a `device` set (address space 1): its numbers are
                            * bound as a device buffer, written and atomically
                            * updated by the shader; a `constant` one's as a
                            * constant buffer */
   unsigned data_index;
   const struct air_md *node;   /* the set's own air.indirect_buffer descriptor */
   /* (GPU-55 G3.3) nested argument buffer parent chain */
   bool is_nested;
   uint8_t parent_depth;
   unsigned parent_chain[AIR_MAX_ARGBUF_DEPTH];
};

struct linked_fn;   /* air_to_nir.c: a linked function's module, read and planned */

struct air_ctx {
   void *mem_ctx;
   const struct air_module *m;
   const struct air_function *fn;
   nir_shader *nir;
   nir_builder b;

   const struct air_to_nir_options *options;
   struct air_shader_info *info;

   /* translated values, keyed on const struct air_value * */
   struct hash_table *values;
   /* air_block * -> nir_block * */
   struct hash_table *blocks;
   /* a cursor in each block, before its terminator, where phi stores go */
   struct hash_table *phi_cursors;
   /* phi -> nir register decl */
   struct hash_table *phi_regs;
   /* Where this function's constants are built: the top of its entry block,
    * which dominates every use of them. air_get caches a constant the first
    * time it is asked for, so the def has to be somewhere every later block
    * can see; built at the cursor of the first use, a constant shared by a
    * branch and the block after it is a non-dominating use, and nir_repair_ssa
    * turns that into undef on the path that misses the branch.
    */
   nir_cursor const_cursor;
   /* set while a constant is being built there, so that the elements of an
    * aggregate constant -- which come through air_get too -- keep appending
    * after it instead of each restoring the cursor to where the aggregate
    * itself will go, which put a vec before the components it reads */
   bool in_const;

   /* A call of another function in the module becomes a nir_call, and
    * nir_inline_functions folds it in afterwards. These two carry the state
    * that needs: the functions already translated, so a callee shared by two
    * call sites is translated once, and -- while a callee is being
    * translated -- the deref its `ret` has to store through, since a NIR call
    * returns nothing and the convention is an out-parameter at index 0.
    * ret_deref is NULL while the entry point is being translated, which is how
    * emit_return tells the two apart.
    */
   struct hash_table *fns;
   nir_deref_instr *ret_deref;

   /* the functions the pipeline links (options->linked), their modules read and
    * their globals planned before the body is translated (linked_prepare_all) */
   struct linked_fn *linked;
   unsigned num_linked;

   /* pointers stored into scratch at a constant byte offset (scratch_ptr_store): a pointer has no bytes, so the
    * resolution is kept here, keyed by the offset + 1, and a load of a pointer from the same offset gives it back */
   struct hash_table *scratch_ptrs;

   /* ... and, for a callee whose return type is a STRUCT, one out-parameter per
    * member instead of one for the whole value: a NIR function parameter
    * carries a number, and a struct is a tree of values in this translator and
    * never a NIR value at all. ret_fields is indexed by the AIR member number
    * and is NULL for a member that is not a number -- the `[8 x i8]` tail
    * padding that Metal's own vertex-output structs carry, which takes no
    * parameter because nothing may read or write it. num_ret_fields is
    * non-zero only while such a callee is being translated, and that is how
    * emit_return tells this case from the scalar one.
    */
   nir_deref_instr **ret_fields;
   unsigned num_ret_fields;

   /* What each module global resolves to, decided once (plan_globals) and
    * turned into a value in whichever function needs it (materialise_globals).
    * The two are separate because the deciding half has side effects that must
    * happen once -- it appends inline samplers to info->resources and lays out
    * shared and scratch memory -- while the making half emits an nir_def for
    * the byte offset, and a def belongs to the impl that created it. Copying
    * the entry point's values into a callee instead left the callee using the
    * caller's defs, which is a cross-function def/use: nir_repair_ssa then
    * asks the wrong function for its dominance metadata and asserts.
    */
   struct air_global_plan {
      enum air_ptr_class class;
      unsigned binding;
      unsigned offset;      /* bytes, when has_offset */
      bool has_offset;
      bool skip;            /* llvm.* lists, and anything that failed */

      /* A PROGRAM-SCOPE VARIABLE THAT IS A VALUE, not memory. Set by
       * plan_global_folding for a scalar integer global that the module only
       * ever loads and stores WHOLE, whose single store is in its
       * air.static_init constructor, and whose address never escapes. `known`
       * and `bits` are then filled when that store is translated and the value
       * turns out to be a constant -- which it is when it came from a function
       * constant -- and every later load answers with the constant instead of
       * a load_scratch. The scratch slot is still allocated and still written:
       * the fold is an answer on top of memory that is there, not a promise
       * that nothing reads it (air_to_nir.c, AIR_OP_LOAD).
       */
      bool fold;
      bool known;
      uint64_t bits;
      unsigned bit_size;
   } *global_plan;

   /* The translation-time slots: locals and read-only globals that hold a
    * POINTER. Grown as allocas are met; the read-only globals reserve theirs
    * in plan_globals, before any body is translated, and materialise_globals
    * fills each one from the global's initialiser in whatever builder is
    * asking -- the same rule the offsets follow, and for the same reason.
    */
   struct air_slot {
      struct air_val *val;
      const struct air_type *type;      /* what a whole load of it yields */
      const struct air_value *init;     /* a read-only global's initialiser, or NULL */
      /* (GPU-50 B43) every store into the slot and every value loaded from it, in the order they were translated:
       * what slot_read and slot_wrote decide with whether the value held here is the one a load reads */
      struct air_slot_access {
         uint64_t off, size;               /* bytes of the slot */
         const struct air_function *fn;    /* (GPU-55 G3.9) body owning block/from */
         const struct air_block *block;
         const struct air_block *from;     /* a load: the block of the store it was given */
         const struct air_val *val;        /* a store: what it stored; a load: what it was given */
      } *stores, *loads;
      unsigned num_stores, num_loads;
   } *slots;
   unsigned num_slots;

   /* The block translate_body stands in, and the one successor each block of that body takes where its branch folded
    * (-1: all). A one-block callee translated in place (call_in_place) runs in its caller's block, which is why this
    * is not the instruction's own parent. NULL outside a body. */
   const struct air_function *cur_body;
   const struct air_block *cur_block;
   const int *cur_taken_succ;

   /* The reserved texture slot the null texture lives in, or -1 before anything
    * has asked for one. Allocated once per shader and shared by every
    * air.get_null_texture_* call in it, because a module with fifteen of them
    * (fixed_frag_lph_cph) wants one zero texture and not fifteen.
    */
   int null_texture_index;

   /* what the entry point's parameters are */
   unsigned num_params;
   struct air_val **params;

   /* the argument buffers the entry point declares, in the order its input
    * metadata lists them, which is the order their members are numbered in */
   unsigned num_argbufs;
   struct air_argbuf *argbufs;

   /* outputs, in the order of the returned struct's fields */
   unsigned num_outputs;
   struct {
      unsigned location;      /* gl_varying_slot or gl_frag_result */
      unsigned index;         /* dual-source index */
      nir_variable *var;
      nir_variable *var2;     /* (GPU-44) [[clip_distance]] 4 to 7, beside 0 to 3 in var */
      bool clip;              /* var and var2 hold an array of clip distances */
      /* (redfin hm-int4) the output's air.function_constant predicate, or NULL */
      const struct air_value *predicate;
      /* (GPU-55 G3.9) dynamic air.render_target index global, or -1 if static */
      int rt_global;
   } *outputs;

   /* (GPU-55 G3.9) Deferred air.render_target inputs (framebuffer fetches) whose
    * target index is a program-scope global computed by air.static_init. */
   struct air_computed_rt_input {
      unsigned param;
      int global;
      int predicate;
      const struct air_type *type;
      const struct air_md *node;
   } computed_rt_inputs[16];
   unsigned num_computed_rt_inputs;

   /* (GPU-55 G3.9) Multi-block call_in_place CFG state: non-NULL while translating
    * an inlined callee directly inside the caller's nir_function_impl. */
   nir_block *inline_entry_block;
   nir_block *inline_ret_block;
   nir_def *inline_ret_reg;
   void *inline_ret_agg;
   const struct air_type *inline_ret_type;
   bool inline_ret_has_ptr;
   struct air_val *inline_ret_ptr;
   unsigned inline_ret_count;
   const struct air_function *inline_stack[16];
   unsigned inline_depth;

   unsigned scratch_size;
   unsigned shared_size;
   unsigned tg_param_plus1;   /* the [[threadgroup(0)]] argument's parameter + 1; 0 none */
   unsigned tg_params_plus1[8];   /* every [[threadgroup(n)]] argument's parameter + 1, by n */

   /* A resource whose air.location_index is not a number but a program-scope
    * variable its air.static_init computes from function constants
    * (VideoToolbox's VTMTSComputeFunction1x1 names every texture so:
    * `ptr addrspace(2) @__metal_implicit_attr_int_expr_86`). Bound at index 0
    * while the parameters are read, which come before the initialisers run,
    * and given the variable's folded value once they have
    * (resolve_computed_locations); absent when the argument's
    * air.function_constant predicate folds to false. */
   struct air_computed_location {
      unsigned param;        /* c->params[param] */
      int global;            /* the index: c->m->globals[global] */
      int predicate;         /* the argument's air.function_constant global, or -1 */
      unsigned resource;     /* c->info->resources[resource] */
   } computed_locations[192];  /* (VideoToolbox's VTMTSComputeFunction has more than 32) */
   unsigned num_computed_locations;
   nir_load_const_instr *tg_bases_block;   /* the bases' UBO index, set once the bindings are all known */
   /* a post-tessellation vertex function's control points (translate_input): the
    * function the module declares to read one, and an input array per struct member */
   const struct air_function *cp_fn;
   nir_variable *cp_vars[32];
   unsigned cp_var_count;
   unsigned cp_count;

   /* pointer phis between DIFFERENT resources (resolve_pointer_phi), by phi */
   struct hash_table *ptr_phis;
   /* an image's level slots (air_image_level_slots), by binding: base + 1, 0 none; and how many */
   unsigned level_base_plus1[16];
   unsigned level_count[16];
   /* every other immediate naming that block (runtime_word), set with it */
   nir_load_const_instr *rt_block_uses[32];
   unsigned num_rt_block_uses;

   /* (GPU-55 G3.11) Pull-model fragment interpolant inputs (AIR_PTR_INTERPOLANT). */
   nir_variable *interp_vars[32];
   unsigned num_interp_vars;

   /* module-scope variables, by their air_global */
   struct hash_table *globals;

   char error[256];
};

bool air_error(struct air_ctx *c, const char *fmt, ...) PRINTFLIKE(2, 3);

/* value bookkeeping */
struct air_val *air_val_ssa(struct air_ctx *c, nir_def *def);
struct air_val *air_val_ptr(struct air_ctx *c, struct air_ptr ptr);
struct air_val *air_get(struct air_ctx *c, const struct air_value *v);
void air_set(struct air_ctx *c, const struct air_value *v, struct air_val *val);
/* two values merged on COND (numbers selected, pointers kept as a choice); NULL with an error */
struct air_val *air_merge_choice(struct air_ctx *c, nir_def *cond, struct air_val *a, struct air_val *b);
/* zero of TYPE as a value (an aggregate of zeros, a null pointer); NULL with an error */
struct air_val *air_zero_val(struct air_ctx *c, const struct air_type *t);
/* the slots of image BINDING's mip levels (nir_air.h, level_of_plus1): *BASE is level 0's, *COUNT of them, the
 * slot after them the hole; made once a binding. false with an error when the texture table has no room */
bool air_image_level_slots(struct air_ctx *c, unsigned binding, bool read, bool write, unsigned *base,
                           unsigned *count);

/* an SSA value, with aggregates and pointers refused */
nir_def *air_get_ssa(struct air_ctx *c, const struct air_value *v);

/* the NIR type of an AIR type: bit size and components */
unsigned air_nir_bit_size(struct air_ctx *c, const struct air_type *t);
unsigned air_nir_components(const struct air_type *t);

/* Records that the shader was translated with a caveat: what it asked for and
 * what was done instead (air_shader_info.notes). Not an error -- translation
 * continues -- and not a warning about our own code: it is for a thing the
 * hardware or this frontend cannot do exactly, where doing something else is
 * still correct. Refusing is air_error; passing over it in silence is the one
 * option this is here to remove.
 */
void air_note(struct air_ctx *c, const char *fmt, ...) PRINTFLIKE(2, 3);

/* memory, by the pointer's class */
/* The reserved texture slot a null texture lives in, allocated on the first
 * air.get_null_texture_* of a shader and shared by the rest of them. Negative
 * when it does not fit, with the reason already in c->error. Across the file
 * boundary because the interface half decides it and the INTRINSIC half asks
 * (air_intrinsics.c).
 */
int air_null_texture_slot(struct air_ctx *c);

/* the binding of the sampler air.get_read_sampler() hands a texel read (iOS 26 and later): no sampler of the
 * shader's, and nothing a sample may name */
#define AIR_READ_SAMPLER_BINDING 0xfffffffeu

nir_def *air_load_ptr(struct air_ctx *c, struct air_ptr ptr, const struct air_type *type,
                      unsigned align);
bool air_store_ptr(struct air_ctx *c, struct air_ptr ptr, nir_def *value, unsigned align);
bool air_argbuf_data_ptr(struct air_ctx *c, struct air_ptr ptr, struct air_ptr *out);
struct air_ptr air_ptr_add(struct air_ctx *c, struct air_ptr ptr, nir_def *bytes);

/* air.* and llvm.* calls; the result is set on the instruction by the callee */
bool air_translate_call(struct air_ctx *c, const struct air_inst *in, const char *name);
/* a call of a function defined in this module, folded in by nir_inline_functions */
bool air_call_in_module(struct air_ctx *c, const struct air_inst *in, const char *name);

#endif /* AIR_PRIVATE_H */
