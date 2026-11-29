project(rendertest)

add_executable(rendertest
        main.c
        b2dwitness.c
        b2dwitness.h
        bumpwitness.c
        bumpwitness.h
        mipwitness.c
        mipwitness.h
        mswitness.c
        mswitness.h
        pmwitness.c
        pmwitness.h
        materialwitness.c
        materialwitness.h
        parallaxwitness.c
        parallaxwitness.h
        tangentwitness.c
        tangentwitness.h
        tangentdatawitness.c
        tangentdatawitness.h
        vkwitness.c
        vkwitness.h
        wfwitness.c
        wfwitness.h
)

target_link_libraries(rendertest PRIVATE BRender::Full BRender::DDI parg brcapture)

target_compile_definitions(rendertest PRIVATE
        RT_REFERENCE_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}/rendertest.txt"
        RT_SCENE_DIR_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}/dat"
)

#
# The software rasteriser is chosen at link time, so which one produced a frame
# is a build fact and belongs in the reference key. softprim registers the name
# pentprim did.
#
set (RT_SOFT_DRIVER "softprmf")

target_compile_definitions(rendertest PRIVATE RT_SOFT_DRIVER="${RT_SOFT_DRIVER}")

if (NOT BRENDER_DISABLE_INSTALL)
    install(TARGETS rendertest DESTINATION ${CMAKE_INSTALL_BINDIR})
endif ()

#
# The corpus is this project's test suite. Each configuration is its own test so
# that a failure names the configuration, and nothing here passes --bless:
# accepting the current output is a deliberate act, not a test.
#
# --history is deliberately not registered - it walks commits and needs a git
# checkout, so it belongs to contrib/run-tests.sh rather than to the build.
#
if (BUILD_TESTING)
    foreach (bpp IN ITEMS 8 15 16 24)
        foreach (mode IN ITEMS zb zs)
            if (mode STREQUAL "zs")
                set(depth --no-depth)
            else ()
                set(depth)
            endif ()

            add_test(NAME "softrend-${bpp}-${mode}"
                     COMMAND rendertest --device softrend --bpp ${bpp} ${depth})
            set_tests_properties("softrend-${bpp}-${mode}" PROPERTIES
                                 ENVIRONMENT "SDL_VIDEODRIVER=offscreen")
        endforeach ()
    endforeach ()

    #
    # The reference scenes: the .gltf files under resources/gltf-reference. They
    # are a second corpus - the same bpp x depth configurations, but a different
    # --scene-dir and an explicit scene list, because they are not fixtures this
    # binary links in. They are kept because they reach states the fixtures do
    # not; drivers/softprim/README.md says what for.
    #
    # The directory is the source of truth for which scenes these are: the list
    # below is a glob of it, never a copy, and contrib/census/run_corpus.sh reads
    # the same set through rendertest --list-scene-dir. CONFIGURE_DEPENDS so a
    # scene added or removed re-configures rather than leaving a stale list.
    #
    # One test per (bpp, mode, scene), so that a failure names the scene.
    #
    # The name deliberately does not start with a device token. The --bless loop
    # in contrib/run-tests.sh rebuilds each corpus test from its name, and it
    # cannot rebuild one that carries a different --scene-dir and scene list, so
    # these are skipped there (as `fixtures' is) rather than
    # blessed as the wrong configuration. Blessing them is deliberate and
    # separate; drivers/softprim/README.md says how.
    #
    file(GLOB RT_REFERENCE_SCENE_FILES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/resources/gltf-reference/*.gltf")
    if (NOT RT_REFERENCE_SCENE_FILES)
        message(FATAL_ERROR "no .gltf under ${CMAKE_SOURCE_DIR}/resources/gltf-reference; the reference-scene tests would register nothing")
    endif ()

    set(RT_REFERENCE_SCENES)
    foreach (f IN LISTS RT_REFERENCE_SCENE_FILES)
        get_filename_component(f "${f}" NAME)
        string(REGEX REPLACE "\\.gltf$" "" f "${f}")
        list(APPEND RT_REFERENCE_SCENES "${f}")
    endforeach ()
    list(SORT RT_REFERENCE_SCENES)

    foreach (bpp IN ITEMS 8 15 16 24)
        foreach (mode IN ITEMS zb zs)
            if (mode STREQUAL "zs")
                set(ref_depth --no-depth)
            else ()
                set(ref_depth)
            endif ()

            foreach (scene IN LISTS RT_REFERENCE_SCENES)
                add_test(NAME "refscenes-${bpp}-${mode}-${scene}"
                         COMMAND rendertest --device softrend --bpp ${bpp} ${ref_depth}
                                 --scene-dir "${CMAKE_SOURCE_DIR}/resources/gltf-reference"
                                 ${scene})
                set_tests_properties("refscenes-${bpp}-${mode}-${scene}" PROPERTIES
                                     ENVIRONMENT "SDL_VIDEODRIVER=offscreen")
            endforeach ()
        endforeach ()
    endforeach ()

    #
    # The same nine scenes through the GL devices, at the driver's own colour
    # buffer: these pass no --bpp, so glrend keys type 8 and glrend1x type 7.
    # One test per (mode, scene) shape, so a failure names the scene. The
    # entries are llvmpipe's, as the fixture ones are, so a run on real
    # hardware reports NO-REFERENCE.
    #
    foreach (mode IN ITEMS zb zs)
        if (mode STREQUAL "zs")
            set(ref_gl_depth --no-depth)
        else ()
            set(ref_gl_depth)
        endif ()

        foreach (dev IN ITEMS glrend glrend1x)
            foreach (scene IN LISTS RT_REFERENCE_SCENES)
                add_test(NAME "refscenes-${dev}-${mode}-${scene}"
                         COMMAND rendertest --device ${dev} ${ref_gl_depth}
                                 --scene-dir "${CMAKE_SOURCE_DIR}/resources/gltf-reference"
                                 ${scene})
                set_tests_properties("refscenes-${dev}-${mode}-${scene}" PROPERTIES
                                     ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")
            endforeach ()
        endforeach ()
    endforeach ()

    # The GL fixture corpus. On glrend the colour buffer's pixel type is an axis
    # here as it is for softrend, so its name is `<device>-<bpp>-<mode>` and the
    # key records the type. --bpp 32 is RGBA_8888, glrend's own colour buffer,
    # and reproduces the stored keys; 15/16/24 are new coverage. --bpp 8 is
    # refused on a GL device, the indexed colour buffer being a GL_R8UI integer
    # attachment the scene's vec4 shader output cannot write.
    #
    # glrend1x has no type axis. Its colour buffer is the window framebuffer,
    # which is RGBA whatever type the token asks for - GL 1.2 has no FBOs, so
    # the driver cannot honour a requested type and all five of its per-type
    # keys were the same picture. Its name is `<device>-<mode>` and it passes no
    # --bpp, keying its own RGBX_888 (7) as the refscenes-glrend1x-* tests below
    # already do.
    #
    # The stored reference is llvmpipe's, so ask for software GL.
    #
    # Both depth modes are registered. 15 of the 106 fixtures place a different
    # frame under --no-depth than under the depth buffer - the same 15 in each
    # fp class for glrend, where the T&L is in the shader - so the z-sorted half
    # is coverage, not a duplicate of the z-buffered one.
    #
    # Unlike glrend, glrend1x's fp class is not inert: the T&L runs in this
    # binary, so the key records it, and scene-blendfog-p2 and
    # scene-blend-p2-persp differ between x87 and declared. Its z-sorted half is
    # likewise coverage: 15 of the 106 fixtures differ under --no-depth, a
    # different 15 from glrend's.
    #
    foreach (mode IN ITEMS zb zs)
        if (mode STREQUAL "zs")
            set(gl_depth --no-depth)
        else ()
            set(gl_depth)
        endif ()

        foreach (bpp IN ITEMS 15 16 24 32)
            add_test(NAME "glrend-${bpp}-${mode}"
                     COMMAND rendertest --device glrend --bpp ${bpp} ${gl_depth})
            set_tests_properties("glrend-${bpp}-${mode}" PROPERTIES
                                 ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")
        endforeach ()

        add_test(NAME "glrend1x-${mode}"
                 COMMAND rendertest --device glrend1x ${gl_depth})
        set_tests_properties("glrend1x-${mode}" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")
    endforeach ()

    add_test(NAME "fixtures"
             COMMAND ${CMAKE_COMMAND}
                     "-DMKRES=$<TARGET_FILE:mkres>"
                     "-DDAT=${CMAKE_CURRENT_SOURCE_DIR}/dat"
                     "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/fixture-check"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture-check.cmake")

    #
    # The scene/fixture invariant, checked through the tool rather than by
    # reading main.c: the default set is whatever --list prints, and the
    # fixtures are what dat/ holds. A name with no file renders nothing and
    # reports NO-REFERENCE; a file with no name is never rendered at all.
    #
    add_test(NAME "scenes-have-fixtures"
             COMMAND ${CMAKE_COMMAND}
                     "-DRENDERTEST=$<TARGET_FILE:rendertest>"
                     "-DDAT=${CMAKE_CURRENT_SOURCE_DIR}/dat"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/scene-check.cmake")
    set_tests_properties("scenes-have-fixtures" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

    #
    # The 2D witness (main.c --2d-witness). Br2D*() reaches the renderer
    # through br_geometry_v1_model::render(), the immediate geometry path the
    # corpus does not otherwise take: the fixtures all go through the scene
    # renderers, and Br2D's only other caller is examples/imgui-demo, which CI
    # does not run. glrend implements that method by storing the caller's model
    # and running the stored draw, so a device that stubs it out - returns OK
    # and lands nothing - fails no other test. The witness drives it and asserts
    # what arrived, so it is a self-check with nothing to bless.
    #
    # All three devices are registered. Unlike the environment witness below it
    # matches a single offscreen, so glrend1x's one-offscreen limit does not
    # apply: there the immediate render is softrend's and glrend1x supplies the
    # rasteriser, giving that rasteriser the 2D path no fixture reaches.
    #
    add_test(NAME "b2dw-softrend" COMMAND rendertest --2d-witness --device softrend)
    set_tests_properties("b2dw-softrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

    foreach (dev IN ITEMS glrend glrend1x)
        add_test(NAME "b2dw-${dev}" COMMAND rendertest --2d-witness --device ${dev})
        set_tests_properties("b2dw-${dev}" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")
    endforeach ()

    #
    # The pixelmap witness (main.c --pm-witness). Host pixelmap writes are not something the
    # corpus can see - it clears to grey and builds its fixtures a pixel at a time - so every
    # writer of a 24-bit pixel is asserted against the others. No device is involved.
    #
    add_test(NAME "matw" COMMAND rendertest --material-witness --device softrend)
    set_tests_properties("matw" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

    add_test(NAME "pmw" COMMAND rendertest --pm-witness --device softrend)
    set_tests_properties("pmw" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

    #
    # The checksum corpus cannot tell whether parallax moved the sample in the right
    # direction or by the right amount. Only glrend and vkrend apply an offset to measure.
    #
    add_test(NAME "pxw-glrend" COMMAND rendertest --parallax-witness --device glrend)
    set_tests_properties("pxw-glrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")

    #
    # The bump-normal witness (main.c --bump-witness). The corpus cannot tell
    # whether the shading normal was perturbed through the right frame: a map
    # sampled with the wrong handedness, or through a frame that carries the
    # mapping's own scale, is a different image in any case, and two frames that
    # are wrong in the same way agree. The witness builds a quad per case, each
    # with a mapping and a map it knows, lights them at a known direction, and
    # checks the shaded pixel against the value the perturbed normal predicts - a
    # self-check, not a stored checksum, so there is nothing to bless. Only
    # glrend and vkrend have a shader that reads the tangent-space normal.
    #
    add_test(NAME "bumpw-glrend" COMMAND rendertest --bump-witness --device glrend)
    set_tests_properties("bumpw-glrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")

    #
    # The tangent-weld witness (main.c --tangent-witness). Welding is what decides which source
    # vertices share one prepared vertex, and a supplied frame is part of a vertex's identity: a
    # model welded too far carries one triangle's frame on another's vertex, which shades
    # plausibly and shows in no picture and in no stored frame. The witness builds its models
    # through the public API and asserts on the prepared groups - the DDI's struct v11model,
    # reached through br_model::prepared - against the frame each case's geometry names, so it is
    # a self-check with nothing to bless. Nothing is drawn, and it needs no device of its own;
    # both front screens run it because that is how every witness here is registered.
    #
    # The tangent-data witness (--tangent-data-witness) is the other end of the same data: glTF's
    # rule that a TANGENT is ignored where the primitive supplies no NORMAL, and the native chunk
    # carrying a frame on some vertices and none on others. Both load and save through files in
    # the memory filesystem, so neither touches the disk.
    #
    add_test(NAME "tangw-glrend" COMMAND rendertest --tangent-witness --device glrend)
    set_tests_properties("tangw-glrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")

    add_test(NAME "tdw-glrend" COMMAND rendertest --tangent-data-witness --device glrend)
    set_tests_properties("tdw-glrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")

    #
    # The wireframe witness (main.c --wireframe-witness). The corpus cannot tell
    # BR_RSTYLE_WIREFRAME from BR_RSTYLE_EDGES - its fixtures are glTF files, and no glTF
    # path carries br_face::flags, so both styles draw the same edges there - and the choice
    # between softrend's two triangle-to-edge conversions is made when the geometry-function
    # chain is built rather than per draw. It uses host pixelmaps and the software renderer,
    # so no device is involved and it runs in both floating-point classes.
    #
    add_test(NAME "wfw" COMMAND rendertest --wireframe-witness --device softrend)
    set_tests_properties("wfw" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

    #
    # The environment-map orientation witness (main.c --env-witness). It is not
    # a fixture: a device offscreen texture cannot be carried through a .gltf,
    # so the witness builds the host and the device map at runtime and asserts
    # the sampled texel against softrend's sphere map. It is a self-check, not a
    # stored checksum, so it has nothing to bless.
    #
    # glrend only. It is the device whose shader projects the environment map,
    # and so the only one that reads the host/device distinction at all:
    # glrend1x's map coordinates come from softrend's transform-and-lighting,
    # which does not use glrend's shader. glrend1x also cannot run the witness -
    # GL 1.x has no FBOs, so its device allows exactly one offscreen and the
    # witness needs two - and softrend cannot render to the RGBA_8888 offscreen
    # the texel readback needs, its RGB rasterisers being 555/565/888 only.
    #
    add_test(NAME "mipw-glrend" COMMAND rendertest --mip-witness --device glrend)
    set_tests_properties("mipw-glrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")

    add_test(NAME "envw-glrend" COMMAND rendertest --env-witness --device glrend)
    set_tests_properties("envw-glrend" PROPERTIES
                         ENVIRONMENT "SDL_VIDEODRIVER=offscreen;LIBGL_ALWAYS_SOFTWARE=true")

    #
    # The vkrend witness (--vk-witness), the second device witness. It is not a
    # fixture either: it drives a vkrend front screen (the one brdemo's --vulkan
    # path builds) and asserts the offscreen pixelmap path and the renderer scene
    # path step by step, so there is no stored checksum to bless.
    #
    # --vk-witness implies --vulkan; both are given to name the front screen
    # explicitly. The witness owns no GL context, so it does not need llvmpipe.
    #
    # vkrend is optional - without a shader compiler it is not built - and the
    # witness cannot drive a front screen that is not there. Without the driver
    # the front screen fails to load and the run reports "Vulkan window
    # requested, but driver can't be loaded", so the test is only registered
    # when the driver is.
    #
    if (BRENDER_HAVE_VK)
        add_test(NAME "vkwitness" COMMAND rendertest --vulkan --vk-witness)
        set_tests_properties("vkwitness" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

        add_test(NAME "pxw-vkrend" COMMAND rendertest --vulkan --parallax-witness)
        set_tests_properties("pxw-vkrend" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

        add_test(NAME "bumpw-vkrend" COMMAND rendertest --vulkan --bump-witness)
        set_tests_properties("bumpw-vkrend" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

        #
        # The two tangent witnesses again, on the Vulkan front screen. They draw nothing, so this
        # is the same assertions through the other front screen rather than a second measurement;
        # it is registered for the reason the parallax and bump witnesses are.
        #
        add_test(NAME "tangw-vkrend" COMMAND rendertest --vulkan --tangent-witness)
        set_tests_properties("tangw-vkrend" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

        add_test(NAME "tdw-vkrend" COMMAND rendertest --vulkan --tangent-data-witness)
        set_tests_properties("tdw-vkrend" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen")

        #
        # The multisample witness (--ms-witness). It is a property rather than a
        # fixture: the same scene is drawn into a single-sampled offscreen and into a
        # multisampled one, and the second must show partial coverage along the shape's
        # edges where the first cannot. Like the two above it drives a vkrend front
        # screen, so it is registered only when the driver is built.
        #
        add_test(NAME "msw-vkrend" COMMAND rendertest --vulkan --ms-witness)
        set_tests_properties("msw-vkrend" PROPERTIES
                             ENVIRONMENT "SDL_VIDEODRIVER=offscreen")
    endif ()
endif ()
