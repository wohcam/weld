#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/types.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#endif

// .NET metadata (ECMA-335 partition II) and CIL: the columns of each metadata table, the coded index families, and
// the operand of each IL opcode.
namespace weld::detail::cil {

// The index spaces of a CLI image besides its addresses: tokens, a table in their top byte and a row (or for table
// 0x70 an offset into the #US heap) in the low 3 bytes, and offsets into the #Strings and #Blob heaps.
enum class Space : std::uint8_t { kToken = 1, kStrings, kBlob };

constexpr std::uint64_t base(Space space) noexcept
{
	return std::uint64_t{static_cast<std::uint8_t>(space)} << kSpaceShift;
}

inline constexpr unsigned kTables = 0x2D;
inline constexpr unsigned kUserStrings = 0x70;

// A column of a metadata table: a fixed number of bytes, a heap offset, an index of one table, or a coded index of
// a family.
enum class Column : std::uint8_t {
	kFixed1,
	kFixed2,
	kFixed4,
	kRva,
	kString,
	kGuid,
	kBlob,
	kTable,
	kCoded,
};

struct ColumnSpec {
	Column column = Column::kFixed2;
	// The table of kTable, the family of kCoded.
	std::uint8_t of = 0;
};

enum class Family : std::uint8_t {
	kTypeDefOrRef,
	kHasConstant,
	kHasCustomAttribute,
	kHasFieldMarshal,
	kHasDeclSecurity,
	kMemberRefParent,
	kHasSemantics,
	kMethodDefOrRef,
	kMemberForwarded,
	kImplementation,
	kCustomAttributeType,
	kResolutionScope,
	kTypeOrMethodDef,
};
using enum Family;
inline constexpr std::size_t kFamilies = std::to_underlying(kTypeOrMethodDef) + 1;

// The tables of each family by tag, 0xFF for a tag no table has.
struct FamilySpec {
	std::uint8_t bits = 0;
	std::array<std::uint8_t, 22> tables{};
	std::uint8_t count = 0;
};

inline constexpr std::array<FamilySpec, kFamilies> kFamilySpecs = {{
	{.bits = 2, .tables = {0x02, 0x01, 0x1B}, .count = 3},
	{.bits = 2, .tables = {0x04, 0x08, 0x17}, .count = 3},
	{.bits = 5,
	 .tables = {0x06, 0x04, 0x01, 0x02, 0x08, 0x09, 0x0A, 0x00, 0x0E, 0x17, 0x14,
		    0x11, 0x1A, 0x1B, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2A, 0x2C, 0x2B},
	 .count = 22},
	{.bits = 1, .tables = {0x04, 0x08}, .count = 2},
	{.bits = 2, .tables = {0x02, 0x06, 0x20}, .count = 3},
	{.bits = 3, .tables = {0x02, 0x01, 0x1A, 0x06, 0x1B}, .count = 5},
	{.bits = 1, .tables = {0x14, 0x17}, .count = 2},
	{.bits = 1, .tables = {0x06, 0x0A}, .count = 2},
	{.bits = 1, .tables = {0x04, 0x06}, .count = 2},
	{.bits = 2, .tables = {0x26, 0x23, 0x27}, .count = 3},
	{.bits = 3, .tables = {0xFF, 0xFF, 0x06, 0x0A, 0xFF}, .count = 5},
	{.bits = 2, .tables = {0x00, 0x1A, 0x23, 0x01}, .count = 4},
	{.bits = 1, .tables = {0x02, 0x06}, .count = 2},
}};

struct TableSpec {
	std::array<ColumnSpec, 9> columns{};
	std::uint8_t count = 0;
};

constexpr ColumnSpec kF1{.column = Column::kFixed1};
constexpr ColumnSpec kF2{.column = Column::kFixed2};
constexpr ColumnSpec kF4{.column = Column::kFixed4};
constexpr ColumnSpec kRva{.column = Column::kRva};
constexpr ColumnSpec kStr{.column = Column::kString};
constexpr ColumnSpec kGuid{.column = Column::kGuid};
constexpr ColumnSpec kBlob{.column = Column::kBlob};
constexpr ColumnSpec table(std::uint8_t t) noexcept
{
	return {.column = Column::kTable, .of = t};
}
constexpr ColumnSpec coded(Family f) noexcept
{
	return {.column = Column::kCoded, .of = std::to_underlying(f)};
}

// The columns of tables 0x00 to 0x2C.
inline constexpr std::array<TableSpec, kTables> kTableSpecs = {{
	{{kF2, kStr, kGuid, kGuid, kGuid}, 5},                                  // Module
	{{coded(kResolutionScope), kStr, kStr}, 3},                             // TypeRef
	{{kF4, kStr, kStr, coded(kTypeDefOrRef), table(0x04), table(0x06)}, 6}, // TypeDef
	{{table(0x04)}, 1},                                                     // FieldPtr
	{{kF2, kStr, kBlob}, 3},                                                // Field
	{{table(0x06)}, 1},                                                     // MethodPtr
	{{kRva, kF2, kF2, kStr, kBlob, table(0x08)}, 6},                        // MethodDef
	{{table(0x08)}, 1},                                                     // ParamPtr
	{{kF2, kF2, kStr}, 3},                                                  // Param
	{{table(0x02), coded(kTypeDefOrRef)}, 2},                               // InterfaceImpl
	{{coded(kMemberRefParent), kStr, kBlob}, 3},                            // MemberRef
	{{kF2, coded(kHasConstant), kBlob}, 3},                                 // Constant
	{{coded(kHasCustomAttribute), coded(kCustomAttributeType), kBlob}, 3},  // CustomAttribute
	{{coded(kHasFieldMarshal), kBlob}, 2},                                  // FieldMarshal
	{{kF2, coded(kHasDeclSecurity), kBlob}, 3},                             // DeclSecurity
	{{kF2, kF4, table(0x02)}, 3},                                           // ClassLayout
	{{kF4, table(0x04)}, 2},                                                // FieldLayout
	{{kBlob}, 1},                                                           // StandAloneSig
	{{table(0x02), table(0x14)}, 2},                                        // EventMap
	{{table(0x14)}, 1},                                                     // EventPtr
	{{kF2, kStr, coded(kTypeDefOrRef)}, 3},                                 // Event
	{{table(0x02), table(0x17)}, 2},                                        // PropertyMap
	{{table(0x17)}, 1},                                                     // PropertyPtr
	{{kF2, kStr, kBlob}, 3},                                                // Property
	{{kF2, table(0x06), coded(kHasSemantics)}, 3},                          // MethodSemantics
	{{table(0x02), coded(kMethodDefOrRef), coded(kMethodDefOrRef)}, 3},     // MethodImpl
	{{kStr}, 1},                                                            // ModuleRef
	{{kBlob}, 1},                                                           // TypeSpec
	{{kF2, coded(kMemberForwarded), kStr, table(0x1A)}, 4},                 // ImplMap
	{{kRva, table(0x04)}, 2},                                               // FieldRVA
	{{kF4, kF4}, 2},                                                        // EncLog
	{{kF4}, 1},                                                             // EncMap
	{{kF4, kF2, kF2, kF2, kF2, kF4, kBlob, kStr, kStr}, 9},                 // Assembly
	{{kF4}, 1},                                                             // AssemblyProcessor
	{{kF4, kF4, kF4}, 3},                                                   // AssemblyOS
	{{kF2, kF2, kF2, kF2, kF4, kBlob, kStr, kStr, kBlob}, 9},               // AssemblyRef
	{{kF4, table(0x23)}, 2},                                                // AssemblyRefProcessor
	{{kF4, kF4, kF4, table(0x23)}, 4},                                      // AssemblyRefOS
	{{kF4, kStr, kBlob}, 3},                                                // File
	{{kF4, kF4, kStr, kStr, coded(kImplementation)}, 5},                    // ExportedType
	{{kF4, kF4, kStr, coded(kImplementation)}, 4},                          // ManifestResource
	{{table(0x02), table(0x02)}, 2},                                        // NestedClass
	{{kF2, kF2, coded(kTypeOrMethodDef), kStr}, 4},                         // GenericParam
	{{coded(kMethodDefOrRef), kBlob}, 2},                                   // MethodSpec
	{{table(0x2A), coded(kTypeDefOrRef)}, 2},                               // GenericParamConstraint
}};

// The operand of an IL instruction: its size in bytes, whether it is a token, and for switch a count of 4-byte
// targets after its 4-byte count.
enum class Operand : std::uint8_t { kNone, k1, k2, k4, k8, kToken, kSwitch, kBad };

constexpr Operand operand(unsigned op) noexcept
{
	if (op <= 0x0D || op == 0x14 || (op >= 0x15 && op <= 0x1E) || op == 0x25 || op == 0x26 || op == 0x2A ||
	    (op >= 0x46 && op <= 0x6E) || op == 0x76 || op == 0x7A || (op >= 0x82 && op <= 0x8B) || op == 0x8E ||
	    (op >= 0x90 && op <= 0xA2) || (op >= 0xB3 && op <= 0xBA) || op == 0xC3 || (op >= 0xD1 && op <= 0xDC) ||
	    op == 0xDF || op == 0xE0) {
		return Operand::kNone;
	}
	if ((op >= 0x0E && op <= 0x13) || op == 0x1F || (op >= 0x2B && op <= 0x37) || op == 0xDE) {
		return Operand::k1;
	}
	if (op == 0x20 || op == 0x22 || (op >= 0x38 && op <= 0x44) || op == 0xDD) {
		return Operand::k4;
	}
	if (op == 0x21 || op == 0x23) {
		return Operand::k8;
	}
	if (op == 0x27 || op == 0x28 || op == 0x29 || op == 0x6F || op == 0x70 || op == 0x71 || op == 0x72 ||
	    op == 0x73 || op == 0x74 || op == 0x75 || op == 0x79 || (op >= 0x7B && op <= 0x81) || op == 0x8C ||
	    op == 0x8D || op == 0x8F || op == 0xA3 || op == 0xA4 || op == 0xA5 || op == 0xC2 || op == 0xC6 ||
	    op == 0xD0) {
		return Operand::kToken;
	}
	if (op == 0x45) {
		return Operand::kSwitch;
	}
	return Operand::kBad;
}

// The operand of the two-byte instruction FE op.
constexpr Operand operand_fe(unsigned op) noexcept
{
	if (op <= 0x05 || op == 0x0F || op == 0x11 || op == 0x13 || op == 0x14 || op == 0x17 || op == 0x18 ||
	    op == 0x1A || op == 0x1D || op == 0x1E) {
		return Operand::kNone;
	}
	if (op == 0x06 || op == 0x07 || op == 0x15 || op == 0x16 || op == 0x1C) {
		return Operand::kToken;
	}
	if (op >= 0x09 && op <= 0x0E) {
		return Operand::k2;
	}
	if (op == 0x12 || op == 0x19) {
		return Operand::k1;
	}
	return Operand::kBad;
}

} // namespace weld::detail::cil
