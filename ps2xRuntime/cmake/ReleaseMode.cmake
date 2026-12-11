include(CheckIPOSupported)

check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_ERROR)

# MKSM: whole-program optimization (/GL + /LTCG) makes the final link of a large recompiled game take tens of
# minutes and many GB of memory; PS2X_ENABLE_LTO=OFF keeps the other optimizations and a normal link.
option(PS2X_ENABLE_LTO "Enable whole-program optimization (/GL, /LTCG) in Release builds" ON)

function(EnableFastReleaseMode TargetName)
    message("> Enabling optimization for: ${TargetName}")
    if(MSVC)
        target_compile_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:
                /O2 # speed
                /Ob2 # inline aggressively
                /Oi # intrinsics
                $<$<BOOL:${PS2X_ENABLE_LTO}>:/GL> # whole program opt (MKSM: PS2X_ENABLE_LTO)
                /Gy # function-level linking
                /Gw # global data in COMDAT
                /GF # string pooling
                /Zc:inline # remove unreferenced inline
                /fp:fast # fast math (graphics friendly)
                /DNDEBUG
                /arch:AVX2 # Advanced Vector Extensions 2
                /GS- # Disable Buffer Security Check (faster)
                $<$<CXX_COMPILER_ID:MSVC>:/Qspectre-> # Disable Spectre mitigations (faster), cl.exe only: clang-cl rejects it
            >
        )

        if(TARGET ${TargetName})
            target_link_options(${TargetName} PRIVATE
                $<$<CONFIG:Release>:
                    $<$<BOOL:${PS2X_ENABLE_LTO}>:/LTCG> # link-time code generation (MKSM: PS2X_ENABLE_LTO)
                    /OPT:REF # remove unreferenced
                    /OPT:ICF # fold identical COMDATs
                >
            )
        endif()
    endif()

    if(NOT PS2X_ENABLE_LTO)
        # MKSM: no interprocedural optimization either (CMake adds /GL and /LTCG for it)
    elseif(IPO_SUPPORTED)
        set_property(TARGET ${TargetName} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    else()
        message(WARNING "Interprocedural optimization not supported: ${ipo_error}")
    endif()
endfunction()