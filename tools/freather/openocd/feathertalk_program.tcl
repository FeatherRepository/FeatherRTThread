# FeatherTalk PSE84 image programming helper.
#
# Hard-won details for KIT_PSE84_EVAL_EPC2 boards that already run in
# DEVELOPMENT life cycle:
#
#   * KitProg3 Test-Mode acquisition has to stay disabled. A board that is
#     already in DEVELOPMENT mode makes OpenOCD abort with
#     "kitprog3: failed to acquire the device / Target is not in Test Mode".
#     The caller must run "kitprog3 acquire_config off" before "init".
#
#   * The CMSIS-flash banks are attached to the cat1d.cm33 target, so the
#     current target has to be switched to cat1d.cm33 before "flash write_image".
#     With cat1d.sys still selected OpenOCD prints
#     "Warn : no flash bank found for address 0x..." and writes nothing at all.
#
#   * The Infineon SMIF flash loader only clears bits. Programming a sector
#     that still holds an older image therefore yields the bitwise AND of the
#     old and the new content instead of the new image. The sectors must be
#     blank first, which "flash write_image erase" takes care of.
#
#   * The flash algorithm needs the CPU halted, otherwise OpenOCD fails with
#     "Error: Target not halted".

proc feathertalk_program_image { image } {
    targets cat1d.cm33

    if {![reset_halt cm33]} {
        error "reset_halt cm33 did not leave CM33 halted"
    }

    # Erases every sector the image covers before programming it.
    flash write_image erase $image

    verify_image $image
    return 1
}

# Restarts the board so the freshly programmed images actually boot.
proc feathertalk_restart {} {
    targets cat1d.cm33

    if {![reset_halt cm33]} {
        error "reset_halt cm33 did not leave CM33 halted"
    }

    resume
    return 1
}
