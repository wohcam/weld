#pragma once

// weld's C++ interface, which follows semantic versioning. A 1.x release may add enumerators to ErrorCode, Phase,
// Profile, Codec, ExecutableFormat and InstructionSet and members to the option and result structs, so a caller
// accepts values it does not know and initializes structs by member name. weld::detail is no part of the interface.
// Error::detail and what weld info prints are for people and may change. Which patch diff writes for a pair may
// change from one release to the next, but by default every 1.x release writes only patches 1.0.0 applies: a codec,
// executable format or instruction set added later is used only when the caller asks for it, and a release before it
// reports such a patch as kUnsupported. Within a release the patch does not depend on the thread count, the system or
// the compiler.

#include "error.hpp"   // IWYU pragma: export
#include "file.hpp"    // IWYU pragma: export
#include "io.hpp"      // IWYU pragma: export
#include "patch.hpp"   // IWYU pragma: export
#include "tree.hpp"    // IWYU pragma: export
#include "version.hpp" // IWYU pragma: export
