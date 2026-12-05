/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * GLSL ES 3.2 compatibility rewriting for the desktop GLSL 4.30 sources
 * emitted by the shader generator.
 *
 * GLSL ES (unlike desktop GLSL) performs no implicit conversions at all:
 * `uint x = 0;`, `if (u > 4)`, `2 * float_var`, `float f = 1;` and
 * `float a[3] = {1.0, 2.0, 3.0};` are all compile errors. Mobile drivers
 * (e.g. PowerVR) enforce this strictly while desktop drivers accept the
 * generator output. This pass rewrites the offending constructs:
 *
 * - Bare integer literals are suffixed (`u` / `.0`) so their type matches
 *   the expression family around them, resolved from a symbol table built
 *   from the flattened source (variables, parameters, struct members,
 *   function return types, `#define` integer constants and the fixed-type
 *   `gl_*` built-ins).
 * - C-style brace initializers (`= {...}`) are rewritten to explicit array
 *   constructors (`= T[](...)`) or struct constructors (`= T(...)`),
 *   including stripping designated-initializer labels (`.field =`).
 * - The `const` qualifier is dropped from function-local declarations whose
 *   initializer is not a pure constant expression (contains a call, an
 *   indexing expression or a non-constant identifier), which GLSL ES
 *   forbids.
 * - The `noperspective` interpolation qualifier (reserved in GLSL ES) is
 *   stripped with word-boundary matching.
 * - `precision highp` statements are injected for every opaque sampler, image
 *   and atomic type used by the source. GLSL ES only defaults sampler2D and
 *   samplerCube to lowp and gives every other opaque type no precision at all
 *   (`'usampler2D' : No precision defined for this type`), while the desktop
 *   sources assume full-precision resources like the MSL/Vulkan backends.
 *
 * No newline is added or removed so driver error messages keep pointing at
 * the original lines.
 *
 * The same file is compiled into the offline test harness
 * (`scripts/run_gles_patch.cc`) which validates stock shaders with glslang
 * in ES 3.2 mode before the changes are shipped.
 */

#pragma once

#ifndef WITH_OPENGL_ES
/* Avoid dead code in desktop builds; the harness defines it manually. */
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef GLES_PATCH_VERBOSE
#  define GLES_PATCH_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#  define GLES_PATCH_LOG(...)
#endif

namespace blender::gpu::gles_patch {

/* -------------------------------------------------------------------- */
/* Tokenization                                                          */

enum class TokKind {
  Ident,
  Int,   /* decimal or hex integer without suffix */
  Uint,  /* integer with u/U suffix */
  Float, /* floating point literal */
  Punct,
};

struct Tok {
  size_t pos = 0;
  uint32_t len = 0;
  TokKind kind = TokKind::Punct;
  bool pp = false;     /* part of a preprocessor directive (logical line) */
  bool pp_end = false; /* last token of a preprocessor directive */
  char punct = '\0';

  std::string str(const std::string &src) const
  {
    return src.substr(pos, len);
  }
};

static bool is_ident_start(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool is_ident_char(char c)
{
  return is_ident_start(c) || (c >= '0' && c <= '9');
}
static bool is_digit(char c)
{
  return c >= '0' && c <= '9';
}

static void tokenize(const std::string &src, std::vector<Tok> &r_toks)
{
  r_toks.clear();
  r_toks.reserve(src.size() / 4 + 8);

  const size_t n = src.size();
  size_t i = 0;
  bool at_line_start = true;
  bool in_pp = false;

  while (i < n) {
    const char c = src[i];

    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (c == '\n') {
        if (in_pp) {
          size_t k = i + 1;
          while (k < n && (src[k] == ' ' || src[k] == '\t' || src[k] == '\r')) {
            k++;
          }
          if (!(k < n && src[k] == '\\')) {
            in_pp = false;
            /* Mark the last token of this directive. */
            if (!r_toks.empty() && r_toks.back().pp) {
              r_toks.back().pp_end = true;
            }
          }
        }
        at_line_start = true;
      }
      i++;
      continue;
    }

    if (c == '/' && i + 1 < n && src[i + 1] == '/') {
      while (i < n && src[i] != '\n') {
        i++;
      }
      continue;
    }
    if (c == '/' && i + 1 < n && src[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) {
        i++;
      }
      i = std::min(i + 2, n);
      continue;
    }

    if (at_line_start && c == '#') {
      in_pp = true;
      at_line_start = false;
      Tok t;
      t.pos = i;
      t.len = 1;
      t.kind = TokKind::Punct;
      t.punct = '#';
      t.pp = true;
      r_toks.push_back(t);
      i++;
      continue;
    }
    at_line_start = false;

    Tok t;
    t.pos = i;
    t.pp = in_pp;

    if (is_digit(c) || (c == '.' && i + 1 < n && is_digit(src[i + 1]))) {
      bool is_float = false;
      size_t k = i;
      if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
        k = i + 2;
        while (k < n && (is_digit(src[k]) || (src[k] >= 'a' && src[k] <= 'f') ||
                         (src[k] >= 'A' && src[k] <= 'F')))
        {
          k++;
        }
        if (k < n && (src[k] == 'u' || src[k] == 'U')) {
          k++;
          t.kind = TokKind::Uint;
        }
        else {
          t.kind = TokKind::Int;
        }
      }
      else {
        while (k < n && is_digit(src[k])) {
          k++;
        }
        if (k < n && src[k] == '.') {
          is_float = true;
          k++;
          while (k < n && is_digit(src[k])) {
            k++;
          }
        }
        if (k < n && (src[k] == 'e' || src[k] == 'E')) {
          size_t k2 = k + 1;
          if (k2 < n && (src[k2] == '+' || src[k2] == '-')) {
            k2++;
          }
          if (k2 < n && is_digit(src[k2])) {
            is_float = true;
            k = k2;
            while (k < n && is_digit(src[k])) {
              k++;
            }
          }
        }
        if (k < n && (src[k] == 'f' || src[k] == 'F')) {
          is_float = true;
          k++;
        }
        else if (k < n && (src[k] == 'u' || src[k] == 'U')) {
          if (!is_float) {
            t.kind = TokKind::Uint;
          }
          k++;
        }
        t.kind = is_float ? TokKind::Float :
                            (t.kind == TokKind::Uint ? TokKind::Uint : TokKind::Int);
      }
      t.len = uint32_t(k - i);
      r_toks.push_back(t);
      i = k;
      continue;
    }

    if (is_ident_start(c)) {
      size_t k = i;
      while (k < n && is_ident_char(src[k])) {
        k++;
      }
      t.kind = TokKind::Ident;
      t.len = uint32_t(k - i);
      r_toks.push_back(t);
      i = k;
      continue;
    }

    t.kind = TokKind::Punct;
    t.punct = c;
    t.len = 1;
    r_toks.push_back(t);
    i++;
  }
}

/* -------------------------------------------------------------------- */
/* Type families                                                         */

enum class Family { NONE, INT, UINT, FLOAT, BOOL, STRUCT };

static Family family_of_type(const std::string &type)
{
  if (type == "int" || type == "ivec2" || type == "ivec3" || type == "ivec4") {
    return Family::INT;
  }
  if (type == "uint" || type == "uvec2" || type == "uvec3" || type == "uvec4") {
    return Family::UINT;
  }
  if (type == "float" || type == "vec2" || type == "vec3" || type == "vec4" ||
      type == "mat2" || type == "mat3" || type == "mat4" || type == "mat2x2" ||
      type == "mat2x3" || type == "mat2x4" || type == "mat3x2" || type == "mat3x3" ||
      type == "mat3x4" || type == "mat4x2" || type == "mat4x3" || type == "mat4x4")
  {
    return Family::FLOAT;
  }
  if (type == "bool" || type == "bvec2" || type == "bvec3" || type == "bvec4") {
    return Family::BOOL;
  }
  if (type == "void") {
    return Family::NONE;
  }
  /* BSL aliases (see gpu_shader_compat_glsl.glsl): float2/float3/float4/... */
  if (type.compare(0, 5, "float") == 0 && is_digit(type[type.size() - 1])) {
    return Family::FLOAT;
  }
  if (type.compare(0, 4, "uint") == 0 && is_digit(type[type.size() - 1])) {
    return Family::UINT;
  }
  if (type.compare(0, 3, "int") == 0 && is_digit(type[type.size() - 1])) {
    return Family::INT;
  }
  if (type.compare(0, 4, "bool") == 0 && is_digit(type[type.size() - 1])) {
    return Family::BOOL;
  }
  if (type.compare(0, 6, "float2") == 0 || type.compare(0, 6, "float3") == 0 ||
      type.compare(0, 6, "float4") == 0)
  {
    return Family::FLOAT;
  }
  return Family::STRUCT; /* unknown or user struct */
}

/* Vector/scalar family of a GLSL type keyword used as a constructor
 * (`int2(...)`, `vec3(...)`, `mat4(...)`, `uint(...)`, ...). The result of a
 * type constructor has the constructed type's family regardless of the
 * argument families: `int2(floor(uv))` is an int-family expression even
 * though its argument is float. */
static Family family_of_type_keyword(const std::string &s)
{
  if (s == "int" || s == "int2" || s == "int3" || s == "int4" || s.compare(0, 4, "ivec") == 0) {
    return Family::INT;
  }
  if (s == "uint" || s == "uint2" || s == "uint3" || s == "uint4" || s.compare(0, 4, "uvec") == 0)
  {
    return Family::UINT;
  }
  if (s == "bool" || s == "bool2" || s == "bool3" || s == "bool4" || s.compare(0, 4, "bvec") == 0)
  {
    return Family::BOOL;
  }
  /* float, vec*, mat*, float2/3/4, floatNxM and other float-like types. */
  return Family::FLOAT;
}

static bool is_qualifier(const std::string &s)
{
  return s == "const" || s == "in" || s == "out" || s == "inout" || s == "uniform" ||
         s == "buffer" || s == "readonly" || s == "writeonly" || s == "coherent" ||
         s == "volatile" || s == "restrict" || s == "shared" || s == "attribute" ||
         s == "varying" || s == "flat" || s == "smooth" || s == "centroid" ||
         s == "sample" || s == "invariant" || s == "precise" || s == "highp" ||
         s == "mediump" || s == "lowp" || s == "layout" || s == "patch" || s == "struct";
}

static bool is_type_keyword(const std::string &s)
{
  if (s == "void" || s == "bool" || s == "int" || s == "uint" || s == "float") {
    return true;
  }
  if (s.compare(0, 3, "vec") == 0 || s.compare(0, 4, "ivec") == 0 ||
      s.compare(0, 4, "uvec") == 0 || s.compare(0, 4, "bvec") == 0 ||
      s.compare(0, 3, "mat") == 0)
  {
    return true;
  }
  if (s == "float2" || s == "float3" || s == "float4" || s == "int2" || s == "int3" ||
      s == "int4" || s == "uint2" || s == "uint3" || s == "uint4" || s == "bool2" ||
      s == "bool3" || s == "bool4")
  {
    return true;
  }
  /* Matrix BSL aliases: float2x2, float3x4, ... */
  if (s.size() > 6 && s.compare(0, 5, "float") == 0 && is_digit(s[5])) {
    return true;
  }
  return false;
}

static Family family_of_gl_builtin(const std::string &s)
{
  if (s == "gl_VertexID" || s == "gl_InstanceID" || s == "gl_PrimitiveID" ||
      s == "gl_Layer" || s == "gl_ViewportIndex" || s == "gl_ViewID_OVR" ||
      s == "gl_SampleID" || s == "gl_VertexIndex")
  {
    return Family::INT;
  }
  if (s == "gl_LocalInvocationID" || s == "gl_WorkGroupID" ||
      s == "gl_GlobalInvocationID" || s == "gl_NumWorkGroups" ||
      s == "gl_WorkGroupSize" || s == "gl_LocalInvocationIndex")
  {
    return Family::UINT;
  }
  if (s == "gl_FragCoord" || s == "gl_Position" || s == "gl_PointCoord" ||
      s == "gl_FragDepth" || s == "gl_PointSize")
  {
    return Family::FLOAT;
  }
  if (s == "gl_FrontFacing") {
    return Family::BOOL;
  }
  return Family::NONE;
}

/* Return-type families of GLSL ES built-in functions that are unambiguous
 * (never overloaded across scalar families). Overloadable functions such as
 * `abs`, `min`, `max`, `clamp`, `mix` deliberately resolve to NONE so that
 * their result never imposes a wrong family on neighboring literals. */
static Family family_of_glsl_func(const std::string &s)
{
  static const char *float_funcs[] = {
      "sin",       "cos",           "tan",      "asin",      "acos",       "atan",
      "pow",       "exp",           "log",      "exp2",      "log2",       "sqrt",
      "inversesqrt", "floor",       "trunc",    "round",     "roundEven",  "ceil",
      "fract",     "mod",           "modf",     "step",      "smoothstep", "length",
      "distance",  "dot",           "cross",    "normalize", "reflect",    "refract",
      "faceforward", "transpose",   "determinant", "inverse", "fwidth",    "fwidthFine",
      "fwidthCoarse", "dFdx",       "dFdy",     "dFdxFine",  "dFdxCoarse", "dFdyFine",
      "dFdyCoarse", "interpolateAtCentroid", "interpolateAtSample", "interpolateAtOffset",
      "intBitsToFloat", "uintBitsToFloat", "unpackUnorm2x16", "unpackSnorm2x16",
      "unpackUnorm4x8", "unpackSnorm4x8", "unpackHalf2x16", "unpackHalf3x2",
      "unpackSnorm3x10_1x2", "unpackUnorm3x10_1x2", "unpackInt2x16x8", "unpackUint2x16x8"};
  static const char *uint_funcs[] = {"floatBitsToUint",
                                      "packHalf2x16",
                                      "packUnorm2x16",
                                      "packSnorm2x16",
                                      "packUnorm4x8",
                                      "packSnorm4x8",
                                      "packHalf3x2",
                                      "packSnorm3x10_1x2",
                                      "packUnorm3x10_1x2",
                                      "packInt2x16x8",
                                      "packUint2x16x8"};
  static const char *int_funcs[] = {"floatBitsToInt"};
  for (const char *f : float_funcs) {
    if (s == f) {
      return Family::FLOAT;
    }
  }
  for (const char *f : uint_funcs) {
    if (s == f) {
      return Family::UINT;
    }
  }
  for (const char *f : int_funcs) {
    if (s == f) {
      return Family::INT;
    }
  }
  return Family::NONE;
}

/* -------------------------------------------------------------------- */
/* Edits                                                                 */

struct Edit {
  size_t pos = 0;
  size_t len = 0; /* characters to replace */
  std::string text;
};

static void apply_edits(std::string &src, std::vector<Edit> edits)
{
  std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) {
    return a.pos > b.pos;
  });
  size_t last_pos = SIZE_MAX;
  for (auto it = edits.begin(); it != edits.end();) {
    if (it->pos + it->len > last_pos) {
      it = edits.erase(it);
      continue;
    }
    last_pos = it->pos;
    ++it;
  }
  for (const Edit &e : edits) {
    src.replace(e.pos, e.len, e.text);
  }
}

static bool token_is(const std::string &src, const Tok &t, const char *s)
{
  return t.kind == TokKind::Ident && src.compare(t.pos, t.len, s) == 0;
}

static std::string tok_str(const std::string &src, const Tok &t)
{
  return src.substr(t.pos, t.len);
}

/* Skip an attribute group `[[ ... ]]` starting at `i`. Returns the index
 * past the group, or `i` when this is not an attribute. */
static size_t skip_attribute(const std::vector<Tok> &toks, size_t i)
{
  const size_t n = toks.size();
  if (i + 1 >= n || toks[i].punct != '[' || toks[i + 1].punct != '[') {
    return i;
  }
  i += 2;
  int depth = 0;
  while (i < n) {
    if (toks[i].kind == TokKind::Punct) {
      if (toks[i].punct == '[') {
        depth++;
      }
      else if (toks[i].punct == ']') {
        if (depth == 0) {
          return i + 1;
        }
        depth--;
      }
    }
    i++;
  }
  return i;
}

/* Skip a balanced bracket group starting at '['; returns index past ']'. */
static size_t skip_group(const std::vector<Tok> &toks, size_t i, char open, char close)
{
  const size_t n = toks.size();
  if (i >= n || toks[i].punct != open) {
    return i;
  }
  int depth = 1;
  i++;
  while (i < n && depth > 0) {
    if (toks[i].kind == TokKind::Punct) {
      if (toks[i].punct == open) {
        depth++;
      }
      else if (toks[i].punct == close) {
        depth--;
      }
    }
    i++;
  }
  return i;
}

/* -------------------------------------------------------------------- */
/* Symbol tables                                                         */

struct VarInfo {
  Family fam = Family::NONE;
  std::string type_name; /* struct type name when fam == STRUCT */
  /* Scope-aware visibility: the declarator token index and the enclosing
   * brace pair (0 / SIZE_MAX for file scope). Without this, a parameter
   * named like a local of another function (e.g. `float2 ofs` in a later
   * function shadowing a `uint ofs` local) would resolve to the wrong
   * family and make literals get the wrong suffix. */
  size_t decl_tok = 0;
  size_t scope_open = 0;
  size_t scope_close = SIZE_MAX;
};

struct MemberInfo {
  std::string name;
  Family fam = Family::NONE;
  std::string type_name;
};

/* Function signature: return family plus per-parameter families. GLSL ES has
 * no implicit conversions, so integer literals used as arguments must be
 * typed against the parameter families (`_get(view, 0)` with a `uint`
 * parameter needs `0u`). */
struct FuncSig {
  Family ret = Family::NONE;
  std::vector<Family> params;
};

struct SymbolTables {
  std::vector<std::pair<std::string, VarInfo>> vars;
  std::vector<std::pair<std::string, FuncSig>> funcs;
  std::vector<std::pair<std::string, std::vector<MemberInfo>>> structs;
  std::vector<std::pair<std::string, Family>> consts;
  std::vector<std::string> macro_names;

  const VarInfo *find_var(const std::string &name, size_t use_tok) const
  {
    for (size_t i = vars.size(); i-- > 0;) {
      /* `<=` (not `<`) so that a declaration's own initializer resolves the
       * declared variable: in `for (int i = 0; i < 4; ++i)` the literal `0`
       * would otherwise fall through to an enclosing `uint i` loop variable
       * and take a wrong `u` suffix. */
      if (vars[i].first == name && vars[i].second.decl_tok <= use_tok &&
          vars[i].second.scope_open <= use_tok && use_tok <= vars[i].second.scope_close)
      {
        return &vars[i].second;
      }
    }
    return nullptr;
  }
  Family find_func(const std::string &name) const
  {
    /* Overload sets with different return families are ambiguous: hint NONE
     * (literal neighbor typing still applies, operand re-typing does not). */
    Family found = Family::NONE;
    bool any = false;
    for (const auto &f : funcs) {
      if (f.first == name) {
        if (any && f.second.ret != found) {
          return Family::NONE;
        }
        found = f.second.ret;
        any = true;
      }
    }
    return found;
  }
  const FuncSig *find_func_sig(const std::string &name) const
  {
    const FuncSig *found = nullptr;
    bool any = false;
    for (const auto &f : funcs) {
      if (f.first == name) {
        if (any && (f.second.ret != found->ret || f.second.params != found->params)) {
          return nullptr;
        }
        found = &f.second;
        any = true;
      }
    }
    return found;
  }
  bool has_func(const std::string &name) const
  {
    for (size_t i = funcs.size(); i-- > 0;) {
      if (funcs[i].first == name) {
        return true;
      }
    }
    return false;
  }
  Family find_const(const std::string &name) const
  {
    for (size_t i = consts.size(); i-- > 0;) {
      if (consts[i].first == name) {
        return consts[i].second;
      }
    }
    return Family::NONE;
  }
  const std::vector<MemberInfo> *find_struct(const std::string &name) const
  {
    for (size_t i = structs.size(); i-- > 0;) {
      if (structs[i].first == name) {
        return &structs[i].second;
      }
    }
    return nullptr;
  }
  bool is_macro(const std::string &name) const
  {
    for (const auto &m : macro_names) {
      if (m == name) {
        return true;
      }
    }
    return false;
  }
};

/* -------------------------------------------------------------------- */
/* Symbol table construction                                             */

/* Parse a type-name token: returns the family and sets is_struct. */
static Family classify_type(
    const std::string &src, const Tok &t, const SymbolTables &sym, std::string &r_type_name)
{
  if (t.kind != TokKind::Ident) {
    return Family::NONE;
  }
  r_type_name = tok_str(src, t);
  if (!is_type_keyword(r_type_name) && sym.find_struct(r_type_name) == nullptr) {
    return Family::NONE;
  }
  return family_of_type(r_type_name);
}

/* Record a variable declaration (name + optional array suffixes). */
static void record_var([[maybe_unused]] SymbolTables &sym,
                       [[maybe_unused]] const std::string &name,
                       [[maybe_unused]] Family fam,
                       [[maybe_unused]] const std::string &type_name,
                       [[maybe_unused]] bool in_struct,
                       [[maybe_unused]] std::vector<MemberInfo> &r_members)
{
}

/* Map each '{' / '}' token index to its matching brace. */
static void compute_brace_matches(const std::vector<Tok> &toks, std::vector<size_t> &r_match)
{
  r_match.assign(toks.size(), SIZE_MAX);
  std::vector<size_t> stack;
  for (size_t i = 0; i < toks.size(); i++) {
    if (toks[i].kind == TokKind::Punct && toks[i].punct == '{') {
      stack.push_back(i);
    }
    else if (toks[i].kind == TokKind::Punct && toks[i].punct == '}' && !stack.empty()) {
      const size_t o = stack.back();
      stack.pop_back();
      r_match[o] = i;
      r_match[i] = o;
    }
  }
}

static void scan_symbols(const std::string &src,
                         const std::vector<Tok> &toks,
                         const std::vector<size_t> &brace_match,
                         SymbolTables &sym)
{
  const size_t n = toks.size();
  size_t i = 0;
  /* Stack of token indices of currently open braces. */
  std::vector<size_t> scope_stack;

  /* Current enclosing scope as a (open, close) brace pair. */
  auto current_scope = [&]() -> std::pair<size_t, size_t> {
    if (scope_stack.empty()) {
      return {0, SIZE_MAX};
    }
    const size_t open = scope_stack.back();
    return {open, brace_match[open]};
  };
  /* Record a variable with the current scope. */
  auto record_scoped_var = [&](const std::string &name,
                               Family fam,
                               const std::string &type_name,
                               size_t decl_tok) {
    std::pair<size_t, size_t> sc = current_scope();
    sym.vars.push_back({name, {fam, type_name, decl_tok, sc.first, sc.second}});
  };

  while (i < n) {
    const Tok &t = toks[i];

    if (t.kind == TokKind::Punct) {
      if (t.punct == '{') {
        scope_stack.push_back(i);
      }
      else if (t.punct == '}' && !scope_stack.empty()) {
        scope_stack.pop_back();
      }
      i++;
      continue;
    }

    /* Preprocessor directives: record plain defines. */
    if (t.pp) {
      if (token_is(src, t, "define") && i + 1 < n && toks[i + 1].kind == TokKind::Ident) {
        const std::string name = tok_str(src, toks[i + 1]);
        sym.macro_names.push_back(name);
        size_t k = i + 2;
        /* Function-like macro: skip the parameter list. */
        if (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '(') {
          k = skip_group(toks, k, '(', ')');
          i = k;
          continue;
        }
        /* Object-like macro with a single number body: constant. */
        if (k < n && (toks[k].kind == TokKind::Int || toks[k].kind == TokKind::Uint)) {
          bool body_is_single = (k + 1 >= n) || !toks[k + 1].pp || toks[k].pp_end;
          if (body_is_single) {
            sym.consts.push_back(
                {name, toks[k].kind == TokKind::Uint ? Family::UINT : Family::INT});
          }
        }
        i = i + 2;
        continue;
      }
      i++;
      continue;
    }

    if (t.kind == TokKind::Ident && token_is(src, t, "struct") && i + 1 < n &&
        toks[i + 1].kind == TokKind::Ident)
    {
      /* Struct definition: `struct Name { ... };` */
      const std::string sname = tok_str(src, toks[i + 1]);
      size_t k = i + 2;
      while (k < n && toks[k].kind == TokKind::Ident && !token_is(src, toks[k], "{")) {
        k++;
      }
      if (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '{') {
        std::vector<MemberInfo> members;
        k++;
        while (k < n && !(toks[k].kind == TokKind::Punct && toks[k].punct == '}')) {
          if (toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
            size_t k2 = skip_attribute(toks, k);
            k = (k2 != k) ? k2 : k + 1;
            continue;
          }
          if (toks[k].kind != TokKind::Ident) {
            k++;
            continue;
          }
          std::string type_name;
          Family fam = classify_type(src, toks[k], sym, type_name);
          if (fam == Family::NONE || is_qualifier(type_name)) {
            k++;
            continue;
          }
          /* member name(s), skipping references and qualifiers */
          size_t m = k + 1;
          while (m < n && ((toks[m].kind == TokKind::Punct &&
                            (toks[m].punct == '&' || toks[m].punct == '*')) ||
                           (toks[m].kind == TokKind::Ident &&
                            is_qualifier(tok_str(src, toks[m])))))
          {
            m++;
          }
          if (m < n && toks[m].kind == TokKind::Ident) {
            const std::string mname = tok_str(src, toks[m]);
            members.push_back({mname, fam, type_name});
          }
          k = std::max(m, k + 1);
          continue;
        }
        sym.structs.push_back({sname, members});
        i = k + 1;
        continue;
      }
      i = k;
      continue;
    }

    /* Uniform/buffer interface blocks: `uniform Name { ... } inst;` */
    if (t.kind == TokKind::Ident &&
        (token_is(src, t, "uniform") || token_is(src, t, "buffer")))
    {
      size_t k = i + 1;
      /* skip qualifiers */
      while (k < n && toks[k].kind == TokKind::Ident && is_qualifier(tok_str(src, toks[k]))) {
        k++;
      }
      if (k + 1 < n && toks[k].kind == TokKind::Ident && toks[k + 1].kind == TokKind::Punct &&
          toks[k + 1].punct == '{')
      {
        /* Treat like a struct: parse members then the instance name. */
        const std::string bname = tok_str(src, toks[k]);
        std::vector<MemberInfo> members;
        size_t m = k + 2;
        int depth = 1;
        while (m < n && depth > 0) {
          if (toks[m].kind == TokKind::Punct) {
            if (toks[m].punct == '{') {
              depth++;
            }
            else if (toks[m].punct == '}') {
              depth--;
              if (depth == 0) {
                break;
              }
            }
            m++;
            continue;
          }
          if (toks[m].kind == TokKind::Ident) {
            std::string type_name;
            Family fam = classify_type(src, toks[m], sym, type_name);
            if (fam != Family::NONE && !is_qualifier(type_name)) {
              size_t m2 = m + 1;
              while (m2 < n && toks[m2].kind == TokKind::Ident &&
                     is_qualifier(tok_str(src, toks[m2])))
              {
                m2++;
              }
              if (m2 < n && toks[m2].kind == TokKind::Ident) {
                members.push_back({tok_str(src, toks[m2]), fam, type_name});
                m = m2;
              }
            }
          }
          m++;
        }
        sym.structs.push_back({bname, members});
        /* Instance name after the closing brace. */
        size_t after = m + 1;
        while (after < n && toks[after].kind == TokKind::Punct && toks[after].punct == '[') {
          after = skip_group(toks, after, '[', ']');
        }
        if (after < n && toks[after].kind == TokKind::Ident &&
            !is_qualifier(tok_str(src, toks[after])))
        {
          record_scoped_var(tok_str(src, toks[after]), Family::STRUCT, bname, after);
        }
        /* Anonymous interface blocks expose their members at global scope;
         * record them as variables so their types resolve. Members of named
         * blocks are recorded too: duplicate names resolve to the same
         * family either way. */
        {
          std::pair<size_t, size_t> sc = current_scope();
          for (const MemberInfo &mi : members) {
            sym.vars.push_back({mi.name, {mi.fam, mi.type_name, i, sc.first, sc.second}});
          }
        }
        i = (after > m + 1) ? after + 1 : m + 1;
        continue;
      }
      i++;
      continue;
    }

    /* Declaration candidates: a type keyword or a known struct name. */
    std::string type_name;
    Family tfam = classify_type(src, t, sym, type_name);
    if (tfam == Family::NONE && !is_type_keyword(type_name)) {
      i++;
      continue;
    }

    size_t j = i + 1;
    /* Skip attributes between type and declarator. */
    while (j + 1 < n && toks[j].kind == TokKind::Punct && toks[j].punct == '[' &&
           toks[j + 1].kind == TokKind::Punct && toks[j + 1].punct == '[')
    {
      j = skip_attribute(toks, j);
    }
    if (j >= n) {
      break;
    }

    /* Function: `TYPE name (` */
    if (toks[j].kind == TokKind::Ident && j + 1 < n && toks[j + 1].kind == TokKind::Punct &&
        toks[j + 1].punct == '(')
    {
      const std::string fname = tok_str(src, toks[j]);
      FuncSig sig;
      sig.ret = tfam;
      /* Parse parameters. Parameters are collected first and recorded with
       * the function-body scope (a prototype has no body and its parameters
       * are not recorded; the definition follows later in the source). */
      std::vector<std::pair<std::string, VarInfo>> params;
      size_t k = j + 2;
      int parens = 1;
      while (k < n && parens > 0) {
        if (toks[k].kind == TokKind::Punct) {
          if (toks[k].punct == '(') {
            parens++;
          }
          else if (toks[k].punct == ')') {
            parens--;
          }
          k++;
          continue;
        }
        if (toks[k].kind == TokKind::Ident && parens == 1) {
          std::string ptype;
          Family pf = classify_type(src, toks[k], sym, ptype);
          if (pf != Family::NONE) {
            sig.params.push_back(pf);
            size_t m = k + 1;
            /* Skip references and qualifiers before the name. */
            while (m < n && ((toks[m].kind == TokKind::Punct &&
                              (toks[m].punct == '&' || toks[m].punct == '*')) ||
                             (toks[m].kind == TokKind::Ident &&
                              is_qualifier(tok_str(src, toks[m])))))
            {
              m++;
            }
            /* Skip array suffixes to find the parameter name. */
            size_t m2 = m;
            while (m2 < n && toks[m2].kind == TokKind::Punct && toks[m2].punct == '[') {
              m2 = skip_group(toks, m2, '[', ']');
            }
            /* `TYPE name` (sized array) or `TYPE[] name` (unsized). */
            if (m2 < n && toks[m2].kind == TokKind::Ident) {
              params.push_back({tok_str(src, toks[m2]), {pf, ptype, m2, 0, SIZE_MAX}});
              k = m2;
            }
            else if (m < n && toks[m].kind == TokKind::Punct && toks[m].punct == '[') {
              /* Unsized array param: `TYPE[] name` — name after ']'. */
              size_t m3 = skip_group(toks, m, '[', ']');
              if (m3 < n && toks[m3].kind == TokKind::Ident) {
                params.push_back({tok_str(src, toks[m3]), {pf, ptype, m3, 0, SIZE_MAX}});
                k = m3;
              }
            }
          }
        }
        k++;
      }
      /* Function body right after the parameter list: record the parameters
       * scoped to the body braces. */
      if (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '{' &&
          brace_match[k] != SIZE_MAX)
      {
        for (std::pair<std::string, VarInfo> &p : params) {
          p.second.scope_open = k;
          p.second.scope_close = brace_match[k];
          sym.vars.push_back({p.first, p.second});
        }
      }
      sym.funcs.push_back({fname, sig});
      i = k;
      continue;
    }

    /* Variable: `TYPE [&] name ...` */
    size_t j2 = j;
    while (j2 < n && toks[j2].kind == TokKind::Punct &&
           (toks[j2].punct == '&' || toks[j2].punct == '*'))
    {
      j2++;
    }
    if (j2 < n && toks[j2].kind == TokKind::Ident && !is_qualifier(tok_str(src, toks[j2]))) {
      const std::string vname = tok_str(src, toks[j2]);
      size_t k = j2 + 1;
      bool has_brackets = false;
      while (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
        has_brackets = true;
        k = skip_group(toks, k, '[', ']');
      }
      if (k < n && toks[k].kind == TokKind::Punct &&
          (toks[k].punct == '=' || toks[k].punct == ';' || toks[k].punct == ',' ||
           toks[k].punct == ')'))
      {
        record_scoped_var(vname, tfam, type_name, j2);
        /* Global constant with a pure literal initializer. */
        if (toks[k].punct == '=' && !has_brackets) {
          size_t k2 = k + 1;
          bool pure = true;
          bool ended = false;
          for (; k2 < n && !toks[k2].pp; k2++) {
            if (toks[k2].kind == TokKind::Punct) {
              if (toks[k2].punct == ';') {
                ended = true;
                break;
              }
              if (toks[k2].punct != '(' && toks[k2].punct != ')' && toks[k2].punct != '-' &&
                  toks[k2].punct != '+')
              {
                pure = false;
                break;
              }
            }
            else if (toks[k2].kind == TokKind::Ident) {
              pure = false;
              break;
            }
          }
          if (pure && ended) {
            sym.consts.push_back({vname, tfam});
          }
        }
        i = j2 + 1;
        continue;
      }
      i = j;
      continue;
    }

    i = j;
    continue;
  }
}

/* -------------------------------------------------------------------- */
/* Expression family resolution                                          */

struct ResolvedExpr {
  Family fam = Family::NONE;
  std::string type_name;
  bool known = false;
  bool is_const = false;
  bool is_call = false;
  size_t call_open = 0; /* token index of '(' when is_call */
  size_t end = 0;       /* token index past the expression */
};

/* Resolve the family of the expression starting at token `i`: a (possibly
 * dotted) identifier with call and indexing suffixes. */
static ResolvedExpr resolve_expr(
    const std::string &src, const std::vector<Tok> &toks, const SymbolTables &sym, size_t i)
{
  const size_t n = toks.size();
  ResolvedExpr res;
  res.end = i + 1;
  if (i >= n || toks[i].kind != TokKind::Ident) {
    return res;
  }

  const std::string base_name = tok_str(src, toks[i]);

  /* Function call? */
  if (i + 1 < n && toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '(') {
    if (is_type_keyword(base_name)) {
      /* Type constructor `int2(...)`, `float3(...)`, `mat4(...)`, `uint(...)`:
       * the result has the constructed type's family, regardless of the
       * argument families (`int2(floor(uv))` is an int expression). */
      res.is_call = true;
      res.call_open = i + 1;
      res.known = true;
      res.fam = family_of_type_keyword(base_name);
      size_t k = skip_group(toks, i + 1, '(', ')');
      res.end = k;
      while (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
        k = skip_group(toks, k, '[', ']');
      }
      res.end = k;
      return res;
    }
    if (!sym.has_func(base_name)) {
      /* GLSL ES built-in function with an unambiguous return family. */
      Family bf = family_of_glsl_func(base_name);
      if (bf != Family::NONE) {
        res.is_call = true;
        res.call_open = i + 1;
        res.known = true;
        res.fam = bf;
        size_t k = skip_group(toks, i + 1, '(', ')');
        res.end = k;
        while (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
          k = skip_group(toks, k, '[', ']');
        }
        res.end = k;
        return res;
      }
      /* Unknown call or a control-flow keyword (`if (...)`): do not consume
       * the parentheses so the contents stay part of the segment. */
      res.known = false;
      res.end = i + 1;
      return res;
    }
    Family f = sym.find_func(base_name);
    res.is_call = true;
    res.call_open = i + 1;
    res.known = (f != Family::NONE);
    res.fam = f;
    size_t k = skip_group(toks, i + 1, '(', ')');
    res.end = k;
    /* Indexing after a call: `foo()[i]`. */
    while (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
      k = skip_group(toks, k, '[', ']');
    }
    res.end = k;
    return res;
  }

  /* Variable, constant or builtin. */
  const VarInfo *v = sym.find_var(base_name, i);
  if (v) {
    res.fam = v->fam;
    res.type_name = v->type_name;
    res.known = (v->fam != Family::NONE);
  }
  else {
    Family c = sym.find_const(base_name);
    if (c != Family::NONE) {
      res.fam = c;
      res.known = true;
      res.is_const = true;
    }
  }
  if (!res.known) {
    Family b = family_of_gl_builtin(base_name);
    if (b != Family::NONE) {
      res.fam = b;
      res.known = true;
    }
  }
  /* Macros with number bodies are constants; unknown macros stay unknown. */
  if (!res.known && sym.is_macro(base_name)) {
    /* Compat-patch integer builtins (`#define gpu_InstanceIndex (gl_InstanceID
     * + gpu_BaseInstance)`). */
    if (base_name == "gpu_InstanceIndex" || base_name == "gpu_BaseInstance") {
      res.fam = Family::INT;
      res.known = true;
    }
    else {
      res.known = false;
    }
  }

  size_t k = i + 1;
  /* Dotted chains and indexing suffixes. */
  while (k < n) {
    if (toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
      k = skip_group(toks, k, '[', ']');
      res.end = k;
      continue;
    }
    if (k + 1 < n && toks[k].kind == TokKind::Punct && toks[k].punct == '.' &&
        toks[k + 1].kind == TokKind::Ident)
    {
      const std::string member = tok_str(src, toks[k + 1]);
      if (res.fam == Family::STRUCT && !res.type_name.empty()) {
        const auto *members = sym.find_struct(res.type_name);
        if (members) {
          for (const auto &mi : *members) {
            if (mi.name == member) {
              res.fam = mi.fam;
              res.type_name = mi.type_name;
              res.known = (mi.fam != Family::NONE);
              break;
            }
          }
        }
      }
      /* Vector swizzles keep the family. */
      k += 2;
      res.end = k;
      /* Method call through the member: `srt.method(args)`. A member
       * followed by '(' is always a call; consume its arguments so their
       * context stays neutral. */
      if (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '(')
      {
        res.is_call = true;
        res.call_open = k;
        size_t c = skip_group(toks, k, '(', ')');
        res.end = c;
        k = c;
      }
      continue;
    }
    break;
  }
  return res;
}

/* -------------------------------------------------------------------- */
/* Segment analysis: literal adaptation                                  */

/* GLSL ES built-ins whose full overload set is float-only. Integer literals
 * passed to them must become float literals (`mod(x, 2)` -> `mod(x, 2.0f)`;
 * there is no implicit int->float conversion in ES). Builtins with integer
 * overloads (min, max, clamp, mix, abs, sign) are intentionally absent. */
static bool builtin_float_only_args(const std::string &s)
{
  static const char *const names[] = {
      "mod",     "pow",   "smoothstep", "step",  "atan",  "degrees", "radians",
      "dot",     "cross", "normalize",  "length", "distance", "reflect", "refract",
      "faceforward", "exp", "exp2",  "log",   "log2",  "sqrt",    "inversesqrt",
      "fract",   "floor", "ceil",      "trunc",  "round", "roundEven", "fma", nullptr};
  for (int i = 0; names[i] != nullptr; i++) {
    if (s == names[i]) {
      return true;
    }
  }
  return false;
}

struct SegmentCtx {
  const std::string *src;
  const std::vector<Tok> *toks;
  const SymbolTables *sym;
  std::vector<Edit> *edits;
  bool *changed;
};

static void analyze_bracket_content(
    const SegmentCtx &ctx, size_t b, size_t e, Family fallback_ctx, bool force_context = false);

/* Detect a constructor/cast group at token i: `TYPE (` where TYPE is a
 * type keyword or a known struct name. Returns the index past the closing
 * ')' or 0 when this is not a constructor group. */
static size_t ctor_group_end(
    const std::string &src, const std::vector<Tok> &toks, const SymbolTables &sym, size_t i)
{
  const size_t n = toks.size();
  if (i + 1 >= n || toks[i].kind != TokKind::Ident) {
    return 0;
  }
  if (!(toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '(')) {
    return 0;
  }
  const std::string name = tok_str(src, toks[i]);
  if (!is_type_keyword(name) && sym.find_struct(name) == nullptr) {
    return 0;
  }
  return skip_group(toks, i + 1, '(', ')');
}

/* Analyze tokens [b, e) of a segment. `hint_fam` is the context family from
 * the assignment/declaration target (Family::NONE when unknown).
 * `fallback_ctx` is the family for bare integer literals when the segment
 * has no assignment/declaration context of its own (e.g. a call argument
 * typed by the callee's parameter family). */
static void analyze_segment_tokens(const SegmentCtx &ctx,
                                   size_t b,
                                   size_t e,
                                   Family hint_fam,
                                   bool is_signature,
                                   Family fallback_ctx = Family::NONE,
                                   bool force_context = false)
{
  const std::vector<Tok> &toks = *ctx.toks;
  const SymbolTables &sym = *ctx.sym;
  const std::string &src = *ctx.src;
  const size_t n = toks.size();
  e = std::min(e, n);

  /* Function signatures (parameter lists) are declarations; literal
   * adaptation never applies to them. */
  if (is_signature) {
    return;
  }
  if (e > b) {
    GLES_PATCH_LOG("seg b=%zu e=%zu [%s]\n", b, e,
                   src.substr(toks[b].pos, toks[e - 1].pos + toks[e - 1].len - toks[b].pos).c_str());
  }

  /* Skip case/default labels. */
  for (size_t i = b; i < e; i++) {
    if ((token_is(src, toks[i], "case") || token_is(src, toks[i], "default")) &&
        i + 1 < e && toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == ':')
    {
      return;
    }
  }

  /* Find the assignment '=' at depth 0. */
  ssize_t assign_idx = -1;
  {
    int depth = 0;
    for (size_t i = b; i < e; i++) {
      if (toks[i].kind == TokKind::Punct) {
        const char p = toks[i].punct;
        if (p == '(' || p == '[') {
          depth++;
        }
        else if (p == ')' || p == ']') {
          depth--;
        }
        else if (p == '=' && depth == 0) {
          const bool prev_cmp = (i > b && toks[i - 1].kind == TokKind::Punct &&
                                 (toks[i - 1].punct == '<' || toks[i - 1].punct == '>' ||
                                  toks[i - 1].punct == '!' || toks[i - 1].punct == '='));
          const bool next_eq = (i + 1 < e && toks[i + 1].kind == TokKind::Punct &&
                                toks[i + 1].punct == '=');
          if (!prev_cmp && !next_eq) {
            assign_idx = ssize_t(i);
            break;
          }
        }
      }
    }
  }

  Family context = Family::NONE;
  bool have_context = false;
  bool is_decl = false;
  bool is_cast = false;
  size_t rhs_begin = b;

  if (assign_idx >= 0) {
    /* LHS: `qualifiers* TYPE name [arr]*` (declaration) or an expression.
     * Skip preprocessor directive tokens from opening `#if`/`#ifdef` lines
     * before the declaration. */
    size_t i = b;
    while (i < size_t(assign_idx) && toks[i].pp) {
      i++;
    }
    /* Skip qualifiers. */
    while (i < size_t(assign_idx) && toks[i].kind == TokKind::Ident &&
           is_qualifier(tok_str(src, toks[i])))
    {
      i++;
    }
    std::string type_name;
    Family tfam = Family::NONE;
    if (i < size_t(assign_idx) && toks[i].kind == TokKind::Ident) {
      tfam = classify_type(src, toks[i], sym, type_name);
      if (tfam != Family::NONE && i + 1 < size_t(assign_idx) &&
          toks[i + 1].kind == TokKind::Ident && !is_qualifier(tok_str(src, toks[i + 1])))
      {
        /* Declaration. */
        context = tfam;
        have_context = true;
        is_decl = true;
        rhs_begin = size_t(assign_idx) + 1;
      }
    }
    if (!have_context) {
      /* Plain assignment: resolve the LHS expression (stop at the
       * compound-assignment operator when present). */
      size_t lhs_end = size_t(assign_idx);
      if (lhs_end > b && toks[lhs_end - 1].kind == TokKind::Punct &&
          (toks[lhs_end - 1].punct == '+' || toks[lhs_end - 1].punct == '-' ||
           toks[lhs_end - 1].punct == '*' || toks[lhs_end - 1].punct == '/' ||
           toks[lhs_end - 1].punct == '%' || toks[lhs_end - 1].punct == '&' ||
           toks[lhs_end - 1].punct == '|' || toks[lhs_end - 1].punct == '^'))
      {
        lhs_end--;
      }
      ResolvedExpr lhs = resolve_expr(src, toks, sym, b);
      if (lhs.known && lhs.end <= lhs_end) {
        context = lhs.fam;
        have_context = true;
      }
      rhs_begin = size_t(assign_idx) + 1;
      /* Index brackets on the assignment LHS are integer contexts too. */
      for (size_t m2 = b; m2 < lhs_end && m2 < e; m2++) {
        if (toks[m2].kind == TokKind::Punct && toks[m2].punct == '[') {
          size_t g = skip_group(toks, m2, '[', ']');
          analyze_bracket_content(ctx, m2 + 1, g - 1, Family::NONE);
          m2 = g - 1;
        }
      }
    }
  }
  else {
    /* `return` at the start of the segment, possibly after preprocessor
     * directive tokens from a closing `#endif` line. */
    size_t eff_b = b;
    while (eff_b < e && toks[eff_b].pp) {
      eff_b++;
    }
    if (eff_b < e && token_is(src, toks[eff_b], "return")) {
      context = hint_fam;
      have_context = (hint_fam != Family::NONE);
      rhs_begin = eff_b + 1;
    }
  }
  if (!have_context && b + 1 < e && toks[b].kind == TokKind::Ident &&
      is_type_keyword(tok_str(src, toks[b])) && toks[b + 1].kind == TokKind::Punct &&
      toks[b + 1].punct == '(')
  {
    /* Explicit conversion: `float(...)`, `uint(...)`, `vec2(...)`. Literal
     * adaptation inside follows the argument families, not the cast. */
    is_cast = true;
    rhs_begin = b;
  }

  if (force_context && !have_context && fallback_ctx != Family::NONE) {
    /* Call arguments of a known family: re-type mismatched operand
     * expressions (`mod(p.x, 2)` with an `ivec2 p` needs `float(p.x)`). */
    context = fallback_ctx;
    have_context = true;
  }

  /* Presence scan over the whole segment (excluding declaration size
   * brackets which are analyzed separately). */
  bool has_float_var = false;
  bool has_uint_var = false;
  bool has_int_var = false;
  bool has_nonconst_int_var = false;
  bool has_int_const = false;
  [[maybe_unused]] bool has_unknown = false;

  size_t i = rhs_begin;
  while (i < e) {
    if (toks[i].kind == TokKind::Punct) {
      if (toks[i].punct == '[') {
        /* Indexing: analyze content separately, skip here. */
        size_t k = skip_group(toks, i, '[', ']');
        analyze_bracket_content(ctx, i + 1, k - 1, Family::NONE);
        i = k;
        continue;
      }
      i++;
      continue;
    }
    if (toks[i].kind == TokKind::Ident) {
      /* Constructor / conversion groups get their own analysis: their
       * arguments are converted anyway, only inner mixing matters. */
      size_t k = ctor_group_end(src, toks, sym, i);
      if (k > i) {
        analyze_bracket_content(ctx, i + 2, k - 1, Family::NONE);
        i = k;
        continue;
      }
      if (is_type_keyword(tok_str(src, toks[i]))) {
        i++;
        continue;
      }
      /* Unknown calls that are not control flow get their arguments analyzed
       * with a neutral context: the caller's value family must not leak into
       * them (e.g. `float x = texel_fetch(index);` must keep `index` int).
       * Float-only builtins (`mod`, `pow`, ...) hint float so bare integer
       * literals become floats (ES has no implicit int->float). */
      if (i + 1 < e && toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '(' &&
          !sym.has_func(tok_str(src, toks[i])) &&
          !token_is(src, toks[i], "if") && !token_is(src, toks[i], "for") &&
          !token_is(src, toks[i], "while") && !token_is(src, toks[i], "switch") &&
          !token_is(src, toks[i], "return") && !token_is(src, toks[i], "else") &&
          !token_is(src, toks[i], "do") && !token_is(src, toks[i], "case"))
      {
        const bool float_only = builtin_float_only_args(tok_str(src, toks[i]));
        const Family arg_hint = float_only ? Family::FLOAT : Family::NONE;
        const bool arg_force = float_only;
        size_t close = skip_group(toks, i + 1, '(', ')');
        if (close > i + 1 && close <= e) {
          size_t open = i + 1;
          close--; /* index of ')' */
          int d = 0;
          size_t arg_b = open + 1;
          for (size_t m = open + 1; m < close; m++) {
            if (toks[m].kind == TokKind::Punct) {
              if (toks[m].punct == '(' || toks[m].punct == '[') {
                d++;
              }
              else if (toks[m].punct == ')' || toks[m].punct == ']') {
                d--;
              }
              else if (toks[m].punct == ',' && d == 0) {
                analyze_bracket_content(ctx, arg_b, m, arg_hint, arg_force);
                arg_b = m + 1;
              }
            }
          }
          analyze_bracket_content(ctx, arg_b, close, arg_hint, arg_force);
          i = close + 1;
          continue;
        }
      }
      ResolvedExpr rx = resolve_expr(src, toks, sym, i);
      if (rx.known) {
        if (rx.fam == Family::FLOAT) {
          has_float_var = true;
        }
        else if (rx.fam == Family::UINT) {
          has_uint_var = true;
        }
        else if (rx.fam == Family::INT) {
          has_int_var = true;
          if (!rx.is_const) {
            has_nonconst_int_var = true;
          }
          else {
            has_int_const = true;
          }
        }
      }
      else {
        has_unknown = true;
      }
      if (rx.is_call) {
        /* Known function arguments are expression contexts of their own.
         * Bare integer literals take the callee's parameter family: ES has
         * no implicit conversions, so `_get(view, 0)` with a `uint`
         * parameter needs `0u`. */
        const FuncSig *sig = (rx.call_open > i) ?
                                 sym.find_func_sig(tok_str(src, toks[i])) :
                                 nullptr;
        size_t open = (rx.call_open > 0) ? rx.call_open : i + 1;
        if (open < e && toks[open].kind == TokKind::Punct && toks[open].punct == '(') {
          size_t close = skip_group(toks, open, '(', ')');
          if (close > open && close <= e) {
            close--; /* index of ')' */
            int d = 0;
            size_t arg_b = open + 1;
            size_t arg_idx = 0;
            for (size_t m = open + 1; m < close; m++) {
              if (toks[m].kind == TokKind::Punct) {
                if (toks[m].punct == '(' || toks[m].punct == '[') {
                  d++;
                }
                else if (toks[m].punct == ')' || toks[m].punct == ']') {
                  d--;
                }
                else if (toks[m].punct == ',' && d == 0) {
                  Family pf = Family::NONE;
                  if (sig != nullptr && arg_idx < sig->params.size()) {
                    pf = sig->params[arg_idx];
                  }
                  analyze_bracket_content(ctx, arg_b, m, pf);
                  arg_b = m + 1;
                  arg_idx++;
                }
              }
            }
            Family pf = Family::NONE;
            if (sig != nullptr && arg_idx < sig->params.size()) {
              pf = sig->params[arg_idx];
            }
            analyze_bracket_content(ctx, arg_b, close, pf);
          }
        }
      }
      /* Index brackets consumed by the expression are integer contexts of
       * their own: analyze their content separately. */
      for (size_t k = i; k < rx.end && k < e; k++) {
        if (toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
          size_t g = skip_group(toks, k, '[', ']');
          analyze_bracket_content(ctx, k + 1, g - 1, Family::NONE);
          k = g - 1;
        }
      }
      i = std::max(rx.end, i + 1);
      continue;
    }
    i++;
  }

  /* Operand-neighbor scan helpers: find the family of the nearest operand
   * to the left / right of a literal. Ternary operators act as barriers so
   * branch literals take the declaration context instead. */
  auto neighbor_family_left = [&](size_t at) -> Family {
    ssize_t j = ssize_t(at) - 1;
    while (j >= ssize_t(b)) {
      const Tok &t = toks[j];
      if (t.kind == TokKind::Int || t.kind == TokKind::Uint) {
        j--;
        continue;
      }
      if (t.kind == TokKind::Float) {
        return Family::FLOAT;
      }
      if (t.kind == TokKind::Punct) {
        if (t.punct == ')' || t.punct == ']') {
          const char open = (t.punct == ')') ? '(' : '[';
          ssize_t k = j - 1;
          int d = 1;
          while (k >= ssize_t(b) && d > 0) {
            if (toks[k].kind == TokKind::Punct) {
              if (toks[k].punct == t.punct) {
                d++;
              }
              else if (toks[k].punct == open) {
                d--;
              }
            }
            k--;
          }
          /* k is the index of the token right before the matching opener
           * (or b - 1); the opener itself is k + 1. */
          const ssize_t opener = k + 1;
          if (opener >= ssize_t(b) && opener < ssize_t(at)) {
            /* Method call `base.method(...)`: resolve the whole call. */
            if (k >= ssize_t(b) && toks[k].kind == TokKind::Punct &&
                toks[k].punct == '.' && k - 1 >= ssize_t(b) &&
                toks[k - 1].kind == TokKind::Ident)
            {
              ssize_t base = k - 1;
              while (base - 2 >= ssize_t(b) && toks[base - 1].kind == TokKind::Punct &&
                     toks[base - 1].punct == '.' && toks[base - 2].kind == TokKind::Ident)
              {
                base -= 2;
              }
              ResolvedExpr rx = resolve_expr(src, toks, sym, size_t(base));
              if (rx.known) {
                return rx.fam;
              }
            }
            else if (k >= ssize_t(b) && toks[k].kind == TokKind::Ident) {
              /* Function or type-constructor call `name(...)`: resolve to
               * its result family (constructors are handled by
               * resolve_expr itself). */
              ResolvedExpr rx = resolve_expr(src, toks, sym, size_t(k));
              if (rx.known) {
                return rx.fam;
              }
            }
            /* Parenthesized sub-expression: resolve its first operand. */
            if (opener + 1 < ssize_t(at) && toks[opener + 1].kind == TokKind::Ident) {
              ResolvedExpr rx = resolve_expr(src, toks, sym, size_t(opener) + 1);
              if (rx.known && rx.end <= size_t(j)) {
                return rx.fam;
              }
            }
          }
          j = k;
          continue;
        }
        if (t.punct == '?' || t.punct == ':') {
          return Family::NONE;
        }
        j--;
        continue;
      }
      if (t.kind == TokKind::Ident) {
        if (is_type_keyword(tok_str(src, t))) {
          return Family::NONE;
        }
        /* Walk back over a dotted chain to its base: `ViewportSize.x`. */
        ssize_t base = j;
        while (base - 2 >= ssize_t(b) && toks[base - 1].kind == TokKind::Punct &&
               toks[base - 1].punct == '.' && toks[base - 2].kind == TokKind::Ident)
        {
          base -= 2;
        }
        ResolvedExpr rx = resolve_expr(src, toks, sym, size_t(base));
        return rx.known ? rx.fam : Family::NONE;
      }
      j--;
    }
    return Family::NONE;
  };
  auto neighbor_family_right = [&](size_t at) -> Family {
    size_t j = at + 1;
    while (j < e) {
      const Tok &t = toks[j];
      if (t.kind == TokKind::Int || t.kind == TokKind::Uint) {
        j++;
        continue;
      }
      if (t.kind == TokKind::Float) {
        return Family::FLOAT;
      }
      if (t.kind == TokKind::Punct) {
        if (t.punct == '(' || t.punct == '[') {
          /* The group is the right operand: resolve its first token when it
           * is a plain sub-expression (`0 + (x + y)`), or skip a call whose
           * name has been handled before. */
          const size_t close = skip_group(toks, j, t.punct, (t.punct == '(') ? ')' : ']');
          if (j > b && toks[j - 1].kind == TokKind::Ident &&
              !is_type_keyword(tok_str(src, toks[j - 1])))
          {
            /* Call or index handled by the ident branch before; skip. */
          }
          else if (close > j + 1 && toks[j + 1].kind == TokKind::Ident) {
            ResolvedExpr rx = resolve_expr(src, toks, sym, j + 1);
            if (rx.known && rx.end <= close) {
              return rx.fam;
            }
          }
          j = close;
          continue;
        }
        if (t.punct == '?' || t.punct == ':') {
          return Family::NONE;
        }
        j++;
        continue;
      }
      if (t.kind == TokKind::Ident) {
        if (is_type_keyword(tok_str(src, t))) {
          return Family::NONE;
        }
        ResolvedExpr rx = resolve_expr(src, toks, sym, j);
        return rx.known ? rx.fam : Family::NONE;
      }
      j++;
    }
    return Family::NONE;
  };

  /* Boolean / comparison expressions keep their operand families; only the
   * literals get neighbor adaptation there, never operand re-typing. */
  bool has_comparison = false;
  for (size_t q = b; q < e; q++) {
    if (toks[q].kind == TokKind::Punct) {
      const char p = toks[q].punct;
      if (p == '<' || p == '>' || p == '&' || p == '|' || p == '^') {
        has_comparison = true;
        break;
      }
      if (p == '=' || p == '!') {
        /* Equality operators (`==`, `!=`) keep operand families too. Mixing
         * `uint_var == 0u` is valid ES and must not be re-typed. */
        if (q + 1 < e && toks[q + 1].kind == TokKind::Punct && toks[q + 1].punct == '=') {
          has_comparison = true;
          break;
        }
      }
    }
  }

  /* Transform. */
  i = rhs_begin;
  while (i < e) {
    const Tok &t = toks[i];
    if (t.kind == TokKind::Punct) {
      if (t.punct == '[') {
        size_t k = skip_group(toks, i, '[', ']');
        /* Bracket contents were handled in the presence scan; skip here. */
        i = k;
        continue;
      }
      i++;
      continue;
    }
    if (t.kind == TokKind::Ident) {
      /* Constructor groups were already sub-analyzed in the presence scan. */
      size_t k = ctor_group_end(src, toks, sym, i);
      if (k > i) {
        i = k;
        continue;
      }
      if (is_type_keyword(tok_str(src, t))) {
        i++;
        continue;
      }
      /* Unknown calls (not control flow) were sub-analyzed in the presence
       * scan; skip them so the outer context does not leak onto arguments. */
      if (i + 1 < e && toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '(' &&
          !sym.has_func(tok_str(src, t)) && !token_is(src, t, "if") &&
          !token_is(src, t, "for") && !token_is(src, t, "while") &&
          !token_is(src, t, "switch") && !token_is(src, t, "return") &&
          !token_is(src, t, "else") && !token_is(src, t, "do") &&
          !token_is(src, t, "case"))
      {
        size_t k2 = skip_group(toks, i + 1, '(', ')');
        if (k2 > i + 1 && k2 <= e) {
          i = k2;
          continue;
        }
      }
    }
    if (t.kind == TokKind::Int) {
      /* Bare integer literal: match the family of its operand neighbors,
       * falling back to the declaration context when no neighbor resolves. */
      const Family lf = neighbor_family_left(i);
      const Family rf = neighbor_family_right(i);
      Family fam;
      if (lf == Family::FLOAT || rf == Family::FLOAT) {
        fam = Family::FLOAT;
      }
      else if (lf == Family::UINT || rf == Family::UINT) {
        fam = Family::UINT;
      }
      else if (lf == Family::INT || rf == Family::INT) {
        fam = Family::INT;
      }
      else {
        fam = (have_context && !is_cast) ? context : fallback_ctx;
      }
      if (fam == Family::FLOAT) {
        /* GLSL ES has no hexadecimal float literal syntax: rewrite a hex
         * integer to its decimal float form (`0x2000` -> `8192.0`). */
        const std::string lit = t.str(src);
        if (lit.size() > 2 && lit[0] == '0' && (lit[1] == 'x' || lit[1] == 'X')) {
          unsigned long long value = strtoull(lit.c_str() + 2, nullptr, 16);
          char buf[32];
          snprintf(buf, sizeof(buf), "%llu.0", (unsigned long long)value);
          ctx.edits->push_back({t.pos, t.len, buf});
        }
        else {
          ctx.edits->push_back({t.pos + t.len, 0, ".0"});
        }
        *ctx.changed = true;
      }
      else if (fam == Family::UINT) {
        ctx.edits->push_back({t.pos + t.len, 0, "u"});
        *ctx.changed = true;
      }
      i++;
      continue;
    }
    if (t.kind == TokKind::Ident && !is_type_keyword(tok_str(src, t)) && !is_cast) {
      ResolvedExpr rx = resolve_expr(src, toks, sym, i);
      /* Re-type mismatched operands of value expressions (never of
       * comparisons) towards the declaration context. */
      if (have_context && !is_cast && !has_comparison) {
        const Family F = context;
        if (F == Family::INT && rx.known && rx.fam == Family::UINT) {
          ctx.edits->push_back({t.pos, 0, "int("});
          size_t end_pos = toks[std::min(rx.end, e) - 1].pos + toks[std::min(rx.end, e) - 1].len;
          ctx.edits->push_back({end_pos, 0, ")"});
          *ctx.changed = true;
          i = std::max(rx.end, i + 1);
          continue;
        }
        if (F == Family::UINT && rx.known && rx.fam == Family::INT) {
          ctx.edits->push_back({t.pos, 0, "uint("});
          size_t end_pos = toks[std::min(rx.end, e) - 1].pos + toks[std::min(rx.end, e) - 1].len;
          ctx.edits->push_back({end_pos, 0, ")"});
          *ctx.changed = true;
          i = std::max(rx.end, i + 1);
          continue;
        }
        if (F == Family::FLOAT && rx.known &&
            (rx.fam == Family::INT || rx.fam == Family::UINT) && !rx.is_const)
        {
          bool has_div = false;
          for (size_t q = rhs_begin; q < e; q++) {
            if (toks[q].kind == TokKind::Punct &&
                (toks[q].punct == '/' || toks[q].punct == '%'))
            {
              has_div = true;
              break;
            }
          }
          if (!has_div) {
            ctx.edits->push_back({t.pos, 0, "float("});
            size_t end_pos = toks[std::min(rx.end, e) - 1].pos + toks[std::min(rx.end, e) - 1].len;
            ctx.edits->push_back({end_pos, 0, ")"});
            *ctx.changed = true;
          }
          i = std::max(rx.end, i + 1);
          continue;
        }
      }
      i = std::max(rx.end, i + 1);
      continue;
    }
    i++;
  }
}

/* Index brackets are integer contexts of their own (the indexed value's
 * family does not apply to the index expression). */
static void analyze_bracket_content(
    const SegmentCtx &ctx, size_t b, size_t e, Family fallback_ctx, bool force_context)
{
  if (b >= e) {
    return;
  }
  analyze_segment_tokens(ctx, b, e, Family::NONE, false, fallback_ctx, force_context);
}

/* -------------------------------------------------------------------- */
/* Pass: integer literal adaptation                                      */

static bool pass_literal_adaptation(const std::string &src,
                                    const std::vector<Tok> &toks,
                                    const SymbolTables &sym,
                                    std::string &r_out)
{
  std::vector<Edit> edits;
  bool changed = false;
  SegmentCtx ctx{&src, &toks, &sym, &edits, &changed};

  const size_t n = toks.size();
  std::vector<Family> ret_stack;
  ret_stack.push_back(Family::NONE);

  size_t i = 0;
  size_t seg_begin = 0;
  int group_depth = 0; /* (), [] nesting inside the current segment */

  auto flush = [&](size_t seg_end, Family hint, bool is_signature) {
    if (seg_end > seg_begin) {
      analyze_segment_tokens(ctx, seg_begin, seg_end, hint, is_signature);
    }
  };
  auto flush_pp = [&](size_t seg_end) {
    /* Preprocessor bodies: analyze with a neutral hint; single-token number
     * bodies are protected by the caller. */
    if (seg_end > seg_begin) {
      analyze_segment_tokens(ctx, seg_begin, seg_end, Family::NONE, true);
    }
  };

  while (i < n) {
    const Tok &t = toks[i];

    if (t.kind == TokKind::Punct && t.punct == '{') {
      /* Function body? Look back for `name (...) {`. */
      ssize_t j = ssize_t(i) - 1;
      while (j >= 0 && toks[j].kind == TokKind::Punct && toks[j].punct == ']') {
        j = ssize_t(skip_group(toks, size_t(j), '[', ']')) - 1;
      }
      Family pushed = ret_stack.back();
      bool is_signature = false;
      if (j >= 0 && toks[j].kind == TokKind::Punct && toks[j].punct == ')' && j >= 1) {
        ssize_t k = j - 1;
        int parens = 1;
        while (k >= 0 && parens > 0) {
          if (toks[k].kind == TokKind::Punct) {
            if (toks[k].punct == ')') {
              parens++;
            }
            else if (toks[k].punct == '(') {
              parens--;
            }
          }
          k--;
        }
        if (k >= 0 && toks[k].kind == TokKind::Ident && k + 1 < size_t(i) &&
            toks[k + 1].kind == TokKind::Punct && toks[k + 1].punct == '(' &&
            !token_is(src, toks[k], "if") && !token_is(src, toks[k], "for") &&
            !token_is(src, toks[k], "while") && !token_is(src, toks[k], "switch") &&
            !token_is(src, toks[k], "do") && !token_is(src, toks[k], "else"))
        {
          /* After the backwards walk, k points at the function name and
           * k+1 at its '('. Control-flow keywords (`if (...) {`) are not
           * function bodies: keep the enclosing return family as the hint
           * so `return a - N * b;` inside an `if` still re-types `N`. */
          pushed = sym.find_func(tok_str(src, toks[k]));
          is_signature = sym.has_func(tok_str(src, toks[k]));
        }
      }
      flush(i, ret_stack.back(), is_signature);
      seg_begin = i + 1;
      group_depth = 0;
      ret_stack.push_back(pushed);
      i++;
      continue;
    }
    if (t.kind == TokKind::Punct && t.punct == '}') {
      flush(i, ret_stack.back(), false);
      seg_begin = i + 1;
      group_depth = 0;
      if (ret_stack.size() > 1) {
        ret_stack.pop_back();
      }
      i++;
      continue;
    }
    if (t.kind == TokKind::Punct) {
      if (t.punct == '(' || t.punct == '[') {
        group_depth++;
      }
      else if (t.punct == ')' || t.punct == ']') {
        group_depth = std::max(group_depth - 1, 0);
      }
      else if ((t.punct == ';' || t.punct == ',') && group_depth == 0) {
        /* Statements (and for-clauses at paren depth 0) end here. Commas
         * inside groups belong to their enclosing sub-analysis instead. */
        if (t.pp) {
          flush_pp(i);
        }
        else {
          flush(i, ret_stack.back(), false);
        }
        seg_begin = i + 1;
        i++;
        continue;
      }
      i++;
      continue;
    }
    i++;
  }
  flush_pp(n);

  if (!edits.empty()) {
    r_out = src;
    apply_edits(r_out, std::move(edits));
    changed = true;
  }
  return changed;
}

/* -------------------------------------------------------------------- */
/* Pass: C-style brace initializers -> explicit constructors             */

static bool pass_initializer_lists(const std::string &src,
                                   const std::vector<Tok> &toks,
                                   const SymbolTables &sym,
                                   std::string &r_out)
{
  std::vector<Edit> edits;
  bool changed = false;
  const size_t n = toks.size();
  size_t i = 0;

  while (i + 1 < n) {
    if (toks[i].kind == TokKind::Punct && toks[i].punct == '=' && !toks[i].pp &&
        toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '{' && !toks[i + 1].pp)
    {
      const size_t brace_open = i + 1;
      size_t brace_close = skip_group(toks, brace_open, '{', '}');
      if (brace_close >= n || brace_close == brace_open) {
        i = brace_open + 1;
        continue;
      }
      brace_close--; /* index of the matching '}' */

      /* Look back for `TYPE name [N]* =` (skip array suffixes). */
      bool looks_like_decl = false;
      std::string type_name;
      bool is_struct = false;
      bool has_array_suffix = false;
      bool is_const_decl = false;
      std::string decl_name;
      {
        ssize_t tj = ssize_t(i) - 1;
        /* Skip array suffixes backwards: `]` ... `[`, ending on the name. */
        while (tj >= 0 && toks[tj].kind == TokKind::Punct && toks[tj].punct == ']') {
          has_array_suffix = true;
          int bd = 1;
          tj--;
          while (tj >= 0 && bd > 0) {
            if (toks[tj].kind == TokKind::Punct) {
              if (toks[tj].punct == ']') {
                bd++;
              }
              else if (toks[tj].punct == '[') {
                bd--;
              }
            }
            tj--;
          }
        }
        if (tj >= 1 && toks[tj].kind == TokKind::Ident &&
            !is_qualifier(tok_str(src, toks[tj])))
        {
          decl_name = tok_str(src, toks[tj]);
          const std::string type_candidate = tok_str(src, toks[tj - 1]);
          if (is_type_keyword(type_candidate)) {
            type_name = type_candidate;
            looks_like_decl = true;
            is_struct = false;
          }
          else if (sym.find_struct(type_candidate) != nullptr) {
            type_name = type_candidate;
            looks_like_decl = true;
            is_struct = true;
          }
          /* `const` before the type? (const struct arrays cannot use the
           * per-element assignment rewrite; they keep the constructor.) */
          if (tj >= 2 && tok_str(src, toks[tj - 2]) == "const") {
            is_const_decl = true;
          }
        }
      }

      if (looks_like_decl && is_struct && has_array_suffix && !is_const_decl) {
        /* Arrays of structs: PowerVR GLSL ES rejects `Struct[](...)` array
         * constructors ("wrong operand types: arrays of struct / struct").
         * Rewrite the initializer into per-element assignments instead:
         *   Struct name[N] = { a, b };
         * -> Struct name[N]; name[0] = a; name[1] = b;
         * (only for non-const decls; const struct arrays keep the old
         * constructor rewrite). */
        std::vector<std::pair<size_t, size_t>> elems;
        {
          int d = 0;
          size_t es = brace_open + 1;
          for (size_t m = brace_open + 1; m < brace_close; m++) {
            if (toks[m].kind == TokKind::Punct) {
              if (toks[m].punct == '(' || toks[m].punct == '[' || toks[m].punct == '{') {
                d++;
              }
              else if (toks[m].punct == ')' || toks[m].punct == ']' || toks[m].punct == '}') {
                d--;
              }
              else if (toks[m].punct == ',' && d == 0) {
                if (m > es) {
                  elems.push_back({es, m - 1});
                }
                es = m + 1;
              }
            }
          }
          if (brace_close > es) {
            elems.push_back({es, brace_close - 1});
          }
        }
        /* Statement-terminating ';' after the initializer. */
        size_t semi = brace_close + 1;
        while (semi < n && !(toks[semi].kind == TokKind::Punct && toks[semi].punct == ';')) {
          semi++;
        }
        if (!elems.empty() && semi < n && !toks[brace_open].pp) {
          std::string repl = ";";
          for (size_t e_i = 0; e_i < elems.size(); e_i++) {
            const size_t s = elems[e_i].first;
            const size_t en = elems[e_i].second;
            const size_t spos = toks[s].pos;
            const size_t epos = toks[en].pos + toks[en].len;
            repl += " " + decl_name + "[" + std::to_string(e_i) + "] = " +
                    src.substr(spos, epos - spos) + ";";
          }
          /* Replace from '=' through ';' with the new statements. */
          const size_t rpos = toks[i].pos;
          const size_t rend = toks[semi].pos + toks[semi].len;
          edits.push_back({rpos, rend - rpos, repl});
          changed = true;
          i = semi + 1;
          continue;
        }
      }

      if (looks_like_decl) {
        if (is_struct) {
          /* Struct constructor; strip `.field =` labels. */
          edits.push_back({toks[brace_open].pos, 1, type_name + "("});
          edits.push_back({toks[brace_close].pos, 1, ")"});
          for (size_t m = brace_open + 1; m + 2 < brace_close; m++) {
            if (toks[m].kind == TokKind::Punct && toks[m].punct == '.' &&
                toks[m + 1].kind == TokKind::Ident && toks[m + 2].kind == TokKind::Punct &&
                toks[m + 2].punct == '=')
            {
              edits.push_back(
                  {toks[m].pos, toks[m + 2].pos + toks[m + 2].len - toks[m].pos, ""});
              m += 2;
            }
          }
        }
        else {
          /* Array constructor. */
          edits.push_back({toks[brace_open].pos, 1, type_name + "[]("});
          edits.push_back({toks[brace_close].pos, 1, ")"});
        }
        /* GLSL does not allow a trailing comma before the closing paren. */
        ssize_t last = ssize_t(brace_close) - 1;
        while (last >= 0 && toks[last].kind == TokKind::Punct &&
               (toks[last].punct == ']' || toks[last].punct == ')'))
        {
          const char close = toks[last].punct;
          const char open = (close == ']') ? '[' : '(';
          ssize_t k = last - 1;
          int bd = 1;
          while (k >= 0 && bd > 0) {
            if (toks[k].kind == TokKind::Punct) {
              if (toks[k].punct == close) {
                bd++;
              }
              else if (toks[k].punct == open) {
                bd--;
              }
            }
            k--;
          }
          last = k;
        }
        if (last >= 0 && toks[last].kind == TokKind::Punct && toks[last].punct == ',') {
          edits.push_back({toks[last].pos, 1, ""});
        }
        changed = true;
        i = brace_close + 1;
        continue;
      }
      i = brace_open + 1;
      continue;
    }
    i++;
  }

  if (changed) {
    r_out = src;
    apply_edits(r_out, std::move(edits));
  }
  return changed;
}

/* -------------------------------------------------------------------- */
/* Pass: 1D samplers -> 2D samplers                                       */

/* GLSL ES reserves `sampler1D` (and the texture does not exist). Buffer-like
 * 1D lookups are rewritten to 2D samplers with a zeroed second coordinate:
 *   sampler1D weight_tx;  ->  sampler2D weight_tx;
 *   texture(weight_tx, t) ->  texture(weight_tx, float2(t, 0.0f))  */
static bool pass_sampler1d_to_2d(const std::string &src, std::string &r_out)
{
  std::vector<Tok> toks;
  tokenize(src, toks);
  const size_t n = toks.size();
  std::vector<Edit> edits;
  std::vector<std::string> renamed;

  auto is_1d_type = [](const Tok &t, const std::string &s) {
    if (t.kind != TokKind::Ident) {
      return false;
    }
    const std::string v = s.substr(t.pos, t.len);
    return v == "sampler1D" || v == "isampler1D" || v == "usampler1D";
  };

  for (size_t i = 0; i < n; i++) {
    if (is_1d_type(toks[i], src)) {
      const std::string old = src.substr(toks[i].pos, toks[i].len);
      std::string repl = old.substr(0, old.size() - 2) + "2D";
      edits.push_back({toks[i].pos, toks[i].len, repl});
      if (i + 1 < n && toks[i + 1].kind == TokKind::Ident) {
        renamed.push_back(src.substr(toks[i + 1].pos, toks[i + 1].len));
      }
    }
  }
  if (renamed.empty()) {
    return false;
  }

  auto is_renamed = [&](const Tok &t) {
    if (t.kind != TokKind::Ident) {
      return false;
    }
    const std::string v = src.substr(t.pos, t.len);
    for (const std::string &r : renamed) {
      if (r == v) {
        return true;
      }
    }
    return false;
  };

  for (size_t i = 0; i + 2 < n; i++) {
    if (toks[i].kind != TokKind::Ident) {
      continue;
    }
    const std::string fn = src.substr(toks[i].pos, toks[i].len);
    if (fn != "texture" && fn != "texelFetch") {
      continue;
    }
    if (!(toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '(')) {
      continue;
    }
    if (!is_renamed(toks[i + 2])) {
      continue;
    }
    if (!(i + 3 < n && toks[i + 3].kind == TokKind::Punct && toks[i + 3].punct == ',')) {
      continue;
    }
    /* Coordinate argument: from the token after ',' to the next top-level
     * ',' (texelFetch) or the matching ')' (texture). */
    size_t cs = i + 4;
    size_t ce = cs;
    int d = 0;
    bool found_end = false;
    for (size_t m = cs; m < n; m++) {
      if (toks[m].kind == TokKind::Punct) {
        if (toks[m].punct == '(' || toks[m].punct == '[') {
          d++;
        }
        else if (toks[m].punct == ')' || toks[m].punct == ']') {
          if (d == 0) {
            ce = m;
            found_end = true;
            break;
          }
          d--;
        }
        else if (toks[m].punct == ',' && d == 0) {
          if (fn == "texelFetch") {
            ce = m;
            found_end = true;
            break;
          }
        }
      }
    }
    if (!found_end || ce <= cs) {
      continue;
    }
    const char *open = (fn == "texture") ? "float2(" : "int2(";
    const char *close = (fn == "texture") ? ", 0.0f)" : ", 0)";
    edits.push_back({toks[cs].pos, 0, open});
    edits.push_back({toks[ce].pos, 0, close});
    i = ce;
  }

  if (edits.empty()) {
    return false;
  }
  r_out = src;
  apply_edits(r_out, std::move(edits));
  return true;
}

/* -------------------------------------------------------------------- */
/* Pass: compact SSBO bindings within the ES minimum maximum              */

/* GLSL ES guarantees at least 8 shader storage block bindings
 * (gl_MaxShaderStorageBlocks / MAX_COMBINED limits report 8 on mobile
 * drivers like PowerVR). Create-infos may assign bindings beyond that
 * (9, 10, 11 ...) which fails to compile. The GL runtime resolves the
 * binding of each block through program introspection (GL_BUFFER_BINDING),
 * so renumbering the source-side bindings is transparent. */
static bool pass_ssbo_renumber(const std::string &src, std::string &r_out)
{
  std::vector<Tok> toks;
  tokenize(src, toks);
  const size_t n = toks.size();
  struct SSBODecl {
    size_t binding_tok;
    long value;
  };
  std::vector<SSBODecl> decls;

  for (size_t i = 0; i < n; i++) {
    if (!(toks[i].kind == TokKind::Ident && token_is(src, toks[i], "layout"))) {
      continue;
    }
    if (!(i + 1 < n && toks[i + 1].kind == TokKind::Punct && toks[i + 1].punct == '(')) {
      continue;
    }
    size_t close = skip_group(toks, i + 1, '(', ')');
    if (close <= i + 2) {
      continue;
    }
    /* Find `binding = N` inside the layout group. */
    size_t binding_tok = SIZE_MAX;
    long value = -1;
    for (size_t m = i + 2; m + 2 < close; m++) {
      if (toks[m].kind == TokKind::Ident && token_is(src, toks[m], "binding") &&
          toks[m + 1].kind == TokKind::Punct && toks[m + 1].punct == '=' &&
          (toks[m + 2].kind == TokKind::Int || toks[m + 2].kind == TokKind::Uint))
      {
        binding_tok = m + 2;
        value = strtol(src.substr(toks[m + 2].pos, toks[m + 2].len).c_str(), nullptr, 10);
        break;
      }
    }
    if (binding_tok == SIZE_MAX) {
      continue;
    }
    /* Qualifiers between the layout group and the block keyword. */
    size_t m = close;
    while (m < n && toks[m].kind == TokKind::Ident &&
           (token_is(src, toks[m], "readonly") || token_is(src, toks[m], "writeonly") ||
            token_is(src, toks[m], "coherent") || token_is(src, toks[m], "volatile") ||
            token_is(src, toks[m], "restrict")))
    {
      m++;
    }
    if (m < n && toks[m].kind == TokKind::Ident && token_is(src, toks[m], "buffer")) {
      decls.push_back({binding_tok, value});
    }
    i = close - 1;
  }

  if (decls.empty()) {
    return false;
  }
  long max_binding = 0;
  for (const SSBODecl &d : decls) {
    max_binding = std::max(max_binding, d.value);
  }
  if (max_binding < 8) {
    return false; /* Within the ES minimum; leave untouched. */
  }
  std::vector<Edit> edits;
  long next = 0;
  char buf[16];
  for (const SSBODecl &d : decls) {
    snprintf(buf, sizeof(buf), "%ld", next);
    edits.push_back({toks[d.binding_tok].pos, toks[d.binding_tok].len, buf});
    next++;
  }
  r_out = src;
  apply_edits(r_out, std::move(edits));
  return true;
}

/* -------------------------------------------------------------------- */
/* Pass: drop function-local `const` with non-constant initializers      */

static bool pass_const_drop(const std::string &src,
                            const std::vector<Tok> &toks,
                            const SymbolTables &sym,
                            std::string &r_out)
{
  std::vector<Edit> edits;
  bool changed = false;
  const size_t n = toks.size();

  int brace_depth = 0;
  size_t i = 0;
  std::vector<size_t> struct_close; /* brace depth at which a struct body ends */

  while (i < n) {
    const Tok &t = toks[i];

    if (t.kind == TokKind::Punct) {
      if (t.punct == '{') {
        /* Struct body? `struct Name {` — two identifiers before the brace. */
        if (i >= 2 && toks[i - 1].kind == TokKind::Ident &&
            toks[i - 2].kind == TokKind::Ident && token_is(src, toks[i - 2], "struct"))
        {
          struct_close.push_back(size_t(brace_depth + 1));
        }
        brace_depth++;
      }
      else if (t.punct == '}') {
        brace_depth = std::max(brace_depth - 1, 0);
        while (!struct_close.empty() && struct_close.back() > size_t(brace_depth)) {
          struct_close.pop_back();
        }
      }
      i++;
      continue;
    }
    if (t.kind != TokKind::Ident || !token_is(src, t, "const") || t.pp) {
      i++;
      continue;
    }
    /* In a struct body or at global scope: keep. */
    if (!struct_close.empty() || brace_depth == 0) {
      i++;
      continue;
    }

    /* `const TYPE name [N]* = init;` */
    size_t j = i + 1;
    if (j + 1 >= n || toks[j].kind != TokKind::Ident) {
      i++;
      continue;
    }
    std::string type_name;
    Family tfam = classify_type(src, toks[j], sym, type_name);
    if (tfam == Family::NONE) {
      i++;
      continue;
    }
    size_t k = j + 1;
    /* Skip the declarator name and references. */
    if (k < n && toks[k].kind == TokKind::Punct &&
        (toks[k].punct == '&' || toks[k].punct == '*'))
    {
      k++;
    }
    if (k < n && toks[k].kind == TokKind::Ident) {
      k++;
    }
    while (k < n && toks[k].kind == TokKind::Punct && toks[k].punct == '[') {
      k = skip_group(toks, k, '[', ']');
    }
    if (k >= n || toks[k].kind != TokKind::Punct || toks[k].punct != '=') {
      i++;
      continue;
    }
    /* Initializer until ';' at depth 0. */
    size_t q = k + 1;
    int depth = 0;
    bool non_const = false;
    for (; q < n; q++) {
      if (toks[q].kind == TokKind::Punct) {
        const char p = toks[q].punct;
        if (p == '(' || p == '[') {
          non_const = true;
          depth++;
        }
        else if (p == ')' || p == ']') {
          depth--;
        }
        else if (p == ';' && depth == 0) {
          break;
        }
        continue;
      }
      if (toks[q].kind == TokKind::Ident) {
        const std::string s = tok_str(src, toks[q]);
        if (s != "true" && s != "false" && sym.find_const(s) == Family::NONE) {
          non_const = true;
        }
      }
    }
    if (q >= n) {
      i++;
      continue;
    }
    if (non_const) {
      edits.push_back({t.pos, t.len, ""});
      changed = true;
    }
    i = q + 1;
    continue;
  }

  if (changed) {
    r_out = src;
    apply_edits(r_out, std::move(edits));
  }
  return changed;
}

/* -------------------------------------------------------------------- */
/* Entry point                                                           */

static bool source_contains_token(const std::string &src, const std::string &token)
{
  const size_t len = token.size();
  size_t p = 0;
  while ((p = src.find(token, p)) != std::string::npos) {
    /* Word-boundary match so 'usampler2D' does not count as 'sampler2D'. */
    const bool left_ok = (p == 0) || !is_ident_char(src[p - 1]);
    const bool right_ok = (p + len >= src.size()) || !is_ident_char(src[p + len]);
    if (left_ok && right_ok) {
      return true;
    }
    p += 1;
  }
  return false;
}

static void patch_glsl_source_for_gles(std::string &source)
{
  std::vector<Tok> toks;
  SymbolTables sym;

  /* 1. Strip the reserved `noperspective` qualifier. Word-boundary matching
   * keeps identifiers such as `gp_interp_noperspective` intact. */
  {
    std::string out;
    out.reserve(source.size());
    size_t i = 0;
    const size_t n = source.size();
    while (i < n) {
      if (is_ident_start(source[i])) {
        size_t k = i;
        while (k < n && is_ident_char(source[k])) {
          k++;
        }
        const size_t len = k - i;
        if (len == 13 && source.compare(i, len, "noperspective") == 0) {
          /* Drop the qualifier but keep any whitespace after it. */
        }
        else {
          out.append(source, i, len);
        }
        i = k;
        continue;
      }
      out.push_back(source[i]);
      i++;
    }
    source = std::move(out);
  }

  /* 1b. Rewrite 1D samplers to 2D (GLSL ES reserves `sampler1D`). */
  {
    std::string out;
    if (pass_sampler1d_to_2d(source, out)) {
      source = std::move(out);
    }
  }

  /* 1c. Compact storage-buffer bindings above the ES minimum maximum. */
  {
    std::string out;
    if (pass_ssbo_renumber(source, out)) {
      source = std::move(out);
    }
  }

  /* 2. Build symbol tables (pre-rewrite) and rewrite brace initializers. */
  tokenize(source, toks);
  std::vector<size_t> brace_match;
  compute_brace_matches(toks, brace_match);
  scan_symbols(source, toks, brace_match, sym);
  {
    std::string out;
    if (pass_initializer_lists(source, toks, sym, out)) {
      source = std::move(out);
    }
  }

  /* 3. Rebuild symbol tables and adapt integer literals. */
  tokenize(source, toks);
  sym = SymbolTables();
  compute_brace_matches(toks, brace_match);
  scan_symbols(source, toks, brace_match, sym);
  {
    std::string out;
    if (pass_literal_adaptation(source, toks, sym, out)) {
      source = std::move(out);
    }
  }

  /* 4. Drop non-constant function-local `const` qualifiers. */
  tokenize(source, toks);
  {
    std::string out;
    if (pass_const_drop(source, toks, sym, out)) {
      source = std::move(out);
    }
  }

  /* 5. Default precision for opaque types. GLSL ES gives no default precision
   * to most sampler/image types (and only lowp to sampler2D/samplerCube); a
   * declaration using them without one is a compile error on strict drivers
   * (e.g. `'usampler2D' : No precision defined for this type` on PowerVR).
   * Inject `precision highp T;` for every opaque type present in the source.
   * The list covers exactly the types valid in GLSL ES 3.2 — desktop-only
   * types like sampler3DShadow must not be declared (verified with glslang
   * in ESSL 3.20 mode for every entry). */
  {
    static const char *const opaque_types[] = {
        "sampler2D",       "sampler3D",       "samplerCube",
        "sampler2DShadow", "samplerCubeShadow", "sampler2DArray",
        "sampler2DArrayShadow", "samplerCubeArray", "samplerCubeArrayShadow",
        "isampler2D",      "isampler3D",      "isamplerCube",
        "isampler2DArray", "usampler2D",      "usampler3D",
        "usamplerCube",    "usampler2DArray", "samplerBuffer",
        "isamplerBuffer",  "usamplerBuffer",  "image2D",
        "image3D",         "imageCube",       "imageBuffer",
        "image2DArray",    "iimage2D",        "iimage3D",
        "iimageCube",      "iimageBuffer",    "iimage2DArray",
        "uimage2D",        "uimage3D",        "uimageCube",
        "uimageBuffer",    "uimage2DArray",   "atomic_uint",
        nullptr};
    std::string prec;
    for (int ti = 0; opaque_types[ti] != nullptr; ti++) {
      if (source_contains_token(source, opaque_types[ti])) {
        prec += std::string("precision highp ") + opaque_types[ti] + ";\n";
      }
    }
    if (!prec.empty()) {
      /* Insert after the leading '#version' line (and any consecutive
       * 'precision ...;' lines) so it precedes every use. */
      size_t v = source.find("#version");
      if (v != std::string::npos) {
        size_t pos = source.find('\n', v);
        pos = (pos == std::string::npos) ? source.size() : pos + 1;
        while (pos < source.size()) {
          size_t eol = source.find('\n', pos);
          std::string line = source.substr(
              pos, (eol == std::string::npos) ? source.size() - pos : eol - pos);
          std::string trimmed = line;
          size_t ns = trimmed.find_first_not_of(" \t");
          if (ns == std::string::npos) {
            pos = (eol == std::string::npos) ? source.size() : eol + 1;
            continue;
          }
          trimmed = trimmed.substr(ns);
          if (trimmed.rfind("precision", 0) == 0) {
            pos = (eol == std::string::npos) ? source.size() : eol + 1;
            continue;
          }
          break;
        }
        source.insert(pos, prec);
      }
    }
  }
}

}  // namespace blender::gpu::gles_patch
