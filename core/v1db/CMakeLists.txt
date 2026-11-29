project(v1db)

target_include_directories(brender-inc INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
        )
target_include_directories(brender-inc-ddi INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/ddi>
        $<INSTALL_INTERFACE:include/brender/ddi>
        )

set(DDI_FILES
        )
source_group("DDI" FILES ${DDI_FILES})

set(INC_FILES
        )

set(V1DB_FILES
        animation.c
        actsupt.c
        custsupt.c
        dbquery.c
        dbsetup.c
        def_mat.c
        def_mdl.c
        def_otab.c
        enables.c
        ffhooks.c
        matsupt.c
        mikktspace.c
        modrend.c
        modsupt.c
        otable.c
        ot_trav.c
        pick.c
        prelight.c
        prepmap.c
        prepmatl.c
        prepmesh.c
        preptab.c
        regsupt.c
        render.c
        2d.c
        v1dbfile.c

        mikktspace.h
        v1db.h
        v1db_ip.h
        zsmacro.h
        )

add_library(v1db OBJECT
        ${V1DB_FILES}
        ${INC_FILES}
        ${DDI_FILES}
        )

target_sources(v1db INTERFACE
        FILE_SET include
        TYPE HEADERS
        BASE_DIRS include
        FILES ${INC_FILES}
        )

target_sources(v1db INTERFACE
        FILE_SET ddi
        TYPE HEADERS
        BASE_DIRS ddi
        FILES ${DDI_FILES}
        )

target_include_directories(v1db PRIVATE .)

#
# It welds vertices on exact float equality, so unrounded intermediates make the tangent
# frames depend on the evaluation class. Only the generator, as with savegltf.c: the
# rasterisers keep theirs, because the x87 half of the reference is pentprim's output.
#
include(CheckCCompilerFlag)
check_c_compiler_flag("-ffloat-store" BRENDER_HAVE_FFLOAT_STORE)
if(BRENDER_HAVE_FFLOAT_STORE)
    set_source_files_properties(mikktspace.c PROPERTIES COMPILE_OPTIONS "-ffloat-store")
endif()

target_link_libraries(v1db PRIVATE brender-inc-ddi)
