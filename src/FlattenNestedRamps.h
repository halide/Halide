#ifndef HALIDE_FLATTEN_NESTED_RAMPS_H
#define HALIDE_FLATTEN_NESTED_RAMPS_H

/** \file
 * Defines the lowering pass that flattens nested ramps and broadcasts.
 * */

#include "IR.h"

namespace Halide {
namespace Internal {

/** Take a statement/expression and replace nested ramps and broadcasts.
 * Loops with DeviceAPI::CUDATileIR are left alone, as that backend handles
 * nested vectors itself. */
Stmt flatten_nested_ramps(const Stmt &s);
Expr flatten_nested_ramps(const Expr &e);

/** Replace concat_bits calls with a vector interleave and a reinterpret. */
Stmt lower_concat_bits(const Stmt &s);

}  // namespace Internal
}  // namespace Halide

#endif
