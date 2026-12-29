# ADR-3204: the package's Beat This! model. Included by Install.cmake, and by the install test in a project of its own.
#
#   share/avgen/models/beat_this/beat_this_model.json     what the model is, and its checksum
#   share/avgen/models/beat_this/BeatThis.mlmodelc/       the compiled Core ML model
#   share/avgen/models/beat_this/LICENSE-beat_this.txt    its MIT licence, beside it (and in THIRD-PARTY.md)
# In "AV Gen.app" the same folder is Contents/Resources/models/beat_this.
#
# In:  AVGEN_BEAT_THIS_DIR, the folder tools/models/fetch_beat_this.py wrote (git-ignored, often absent);
#      AVGEN_BEAT_THIS_WEIGHTS_SHA256, the only weights a package may carry;
#      AVGEN_BEAT_THIS_DESTINATION, where the folder goes (default share/avgen/models/beat_this).
# Out: AVGEN_HAVE_BEAT_THIS. A folder that is incomplete, or holds other weights, is left out with a warning: the app
#      refuses such a model anyway (requireShippedModel) and uses the engine's own beats.
set(AVGEN_HAVE_BEAT_THIS FALSE)
if(NOT AVGEN_BEAT_THIS_DESTINATION)
    set(AVGEN_BEAT_THIS_DESTINATION share/avgen/models/beat_this)
endif()
if(EXISTS "${AVGEN_BEAT_THIS_DIR}/beat_this_model.json")
    set(_bt_weights "${AVGEN_BEAT_THIS_DIR}/BeatThis.mlmodelc/weights/weight.bin")
    set(_bt_sum "missing")
    if(EXISTS "${_bt_weights}")
        file(SHA256 "${_bt_weights}" _bt_sum)
    endif()
    if(NOT EXISTS "${AVGEN_BEAT_THIS_DIR}/LICENSE-beat_this.txt")
        message(WARNING "The Beat This! model folder has no licence file: not packaged. Run tools/models/fetch_beat_this.py")
    elseif(NOT _bt_sum STREQUAL AVGEN_BEAT_THIS_WEIGHTS_SHA256)
        message(WARNING "The Beat This! model folder does not hold the weights AV Gen uses: not packaged. "
                        "Run tools/models/fetch_beat_this.py")
    else()
        set(AVGEN_HAVE_BEAT_THIS TRUE)
        install(DIRECTORY "${AVGEN_BEAT_THIS_DIR}/BeatThis.mlmodelc/"
                DESTINATION "${AVGEN_BEAT_THIS_DESTINATION}/BeatThis.mlmodelc")
        install(FILES "${AVGEN_BEAT_THIS_DIR}/beat_this_model.json" DESTINATION "${AVGEN_BEAT_THIS_DESTINATION}")
        install(FILES "${AVGEN_BEAT_THIS_DIR}/LICENSE-beat_this.txt" DESTINATION "${AVGEN_BEAT_THIS_DESTINATION}")
    endif()
endif()
