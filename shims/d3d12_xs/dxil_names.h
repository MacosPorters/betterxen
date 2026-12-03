#pragma once

/*
 * The global names of a DXIL module, read from its LLVM bitcode.
 *
 * A console title's own DXIL shaders can call operations that exist only in the console's shader
 * compiler and driver: functions whose names start with "xbox." (the target build's compute
 * shaders declare, for example, typed loads and stores of that kind). No PC host implements them,
 * and a host's shader converter may fail on them in its own way. The shader gate uses this reader
 * to tell such a shader from an ordinary one.
 *
 * DXIL is LLVM 3.7 bitcode, where the names of a module's functions and globals are the VST_ENTRY
 * records of the module's value symbol table (LLVM "Bitcode File Format": bitstream container,
 * abbreviations, BLOCKINFO, MODULE_BLOCK 8, VALUE_SYMTAB_BLOCK 14). Only that much is read.
 */
#include <cstddef>
#include <cstdint>

enum class BxDxilNames {
    Unreadable,   // not bitcode this reader could walk to the end of the module's symbol table
    None,         // read; no name starts with the prefix
    Found,        // read; `first` holds the first such name
};

/* Looks for a global name starting with `prefix` in the LLVM bitcode at `bitcode`. Every read is
   bounds-checked: the bytes come from a title. */
BxDxilNames bx_dxil_find_name(const uint8_t* bitcode, size_t size, const char* prefix, char* first, size_t first_size);
