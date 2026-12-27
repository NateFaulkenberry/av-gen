# ADR-3361: fail the build of a program that defines its own typeinfo for a standard exception.
function(avgen_check_std_typeinfo target)
    if(APPLE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${PROJECT_SOURCE_DIR}/tools/ci/check_std_typeinfo.sh" "$<TARGET_FILE:${target}>"
            VERBATIM)
    endif()
endfunction()
