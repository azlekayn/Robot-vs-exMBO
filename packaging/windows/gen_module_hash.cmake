# Generate net_module_hash.h from the final exmbonet.dll bytes.
# Invoked by CMake after the DLL is linked (and after any stripping/signing step the build adds).
# INPUT/OUTPUT are absolute paths.
if (NOT INPUT OR NOT OUTPUT)
    message(FATAL_ERROR "gen_module_hash.cmake needs -DINPUT=<dll> -DOUTPUT=<header>")
endif()
if (NOT EXISTS "${INPUT}")
    message(FATAL_ERROR "gen_module_hash.cmake: ${INPUT} does not exist")
endif()
file(SHA256 "${INPUT}" module_sha256)
get_filename_component(out_dir "${OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${out_dir}")
file(WRITE "${OUTPUT}"
    "/* generated from the final exmbonet.dll bytes; do not edit */\n"
    "#define EXMBO_NET_MODULE_SHA256 \"${module_sha256}\"\n")
