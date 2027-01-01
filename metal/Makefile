# ninpia/metal/Makefile — Clean-room Metal 3 Driver (NinpiaMTLDriver.bundle)
# macOS x86_64, minos 15.0, direct-to-GFX11.0.3 ISA via static Mesa NIR/ACO/Addrlib.
# SPDX-License-Identifier: MIT

CC          := /usr/bin/clang
CXX         := /usr/bin/clang++
CFLAGS      := -std=c11 -arch x86_64 -mmacosx-version-min=15.0 \
               -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion \
               -MMD -MP -O2 -g -Iinclude
CXXFLAGS    := -std=c++20 -arch x86_64 -mmacosx-version-min=15.0 \
               -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers \
               -MMD -MP -O2 -g -Iinclude
OBJCXXFLAGS := -std=c++20 -fobjc-arc -arch x86_64 -mmacosx-version-min=15.0 \
               -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers \
               -MMD -MP -O2 -g -Iinclude
SANFLAGS    := -fsanitize=address,undefined -fno-omit-frame-pointer
FRAMEWORKS  := -framework IOKit -framework CoreFoundation
BUNDLE_FW   := -framework Metal -framework Foundation -framework IOKit -framework IOSurface -framework CoreFoundation -lcompression

OBJ_DIR     := ../build/obj/NinpiaMTLDriver
OUT_BUNDLE  := ../build/NinpiaMTLDriver.bundle
OUT_BIN     := $(OUT_BUNDLE)/Contents/MacOS/NinpiaMTLDriver
OUT_PLIST   := $(OUT_BUNDLE)/Contents/Info.plist

MESA_ACO_MK ?= $(if $(wildcard ../third_party/mesa-aco/mesa_aco.mk),../third_party/mesa-aco/mesa_aco.mk,../../build-cache/mesa-aco/mesa_aco.mk)
-include $(MESA_ACO_MK)

AIR_ROOT    := third_party/air-to-nir
AIR_INCS    := -I$(AIR_ROOT)/include -I$(AIR_ROOT)/src

ifdef MESA_ACO_BUILD
MESA_ISYS      := $(patsubst -I%,-isystem %,$(MESA_ACO_INCLUDES))
COMPILER_FLAGS := $(CXXFLAGS) -DNINPIA_AIR_TARGET_AMD_ACO -DNM_AIR_HAS_MESA $(MESA_ACO_CFLAGS) $(MESA_ISYS) $(AIR_INCS)
COMPILER_OBJS  := $(OBJ_DIR)/mtlb_parser.o \
                  $(OBJ_DIR)/bitcode_reader.o \
                  $(OBJ_DIR)/air_metadata.o \
                  $(OBJ_DIR)/air_to_nir.o \
                  $(OBJ_DIR)/ninpia_shader_cache.o \
                  $(OBJ_DIR)/ninpia_aco_pipeline.o \
                  $(OBJ_DIR)/ninpia_aco_gfx.o \
                  $(OBJ_DIR)/ninpia_ds_layout.o \
                  $(OBJ_DIR)/ninpia_color_layout.o
endif

CORE_OBJS := $(OBJ_DIR)/ninpia_va_alloc.o \
             $(OBJ_DIR)/ninpia_transport.o \
             $(OBJ_DIR)/ninpia_slab.o \
             $(OBJ_DIR)/gfx11_pm4.o \
             $(OBJ_DIR)/gfx11_gfx.o \
             $(OBJ_DIR)/ninpia_planner.o

FRONTEND_OBJS := $(OBJ_DIR)/NinpiaMTLDevice.o \
                 $(OBJ_DIR)/NinpiaMTLResources.o \
                 $(OBJ_DIR)/NinpiaMTLPipeline.o \
                 $(OBJ_DIR)/NinpiaMTLIO.o \
                 $(OBJ_DIR)/NinpiaMTLCommand.o

UNIT_BINS := $(OBJ_DIR)/test_va_alloc \
             $(OBJ_DIR)/test_transport_abi_unit \
             $(OBJ_DIR)/test_pm4_unit \
             $(OBJ_DIR)/test_gfx_pm4_unit \
             $(OBJ_DIR)/test_planner_unit \
             $(OBJ_DIR)/test_slab_unit \
             $(OBJ_DIR)/test_shader_cache_unit \
             $(OBJ_DIR)/test_ninpia_mem_policy_unit \
             $(OBJ_DIR)/test_ninpia_cb_coalesce_policy_unit \
             $(OBJ_DIR)/test_ninpia_io_policy_unit \
             $(OBJ_DIR)/test_ninpia_waitq_policy_unit \
             $(OBJ_DIR)/test_ninpia_cache_dir_policy_unit \
             $(OBJ_DIR)/test_ninpia_msaa_policy_unit \
             $(OBJ_DIR)/test_ninpia_htile_policy_unit

.PHONY: all bundle test-unit clean

all: bundle test-unit

$(OBJ_DIR):
	@mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/ninpia_va_alloc.o: src/backend/ninpia_va_alloc.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_transport.o: src/backend/ninpia_transport.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_slab.o: src/backend/ninpia_slab.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ_DIR)/gfx11_pm4.o: src/pm4/gfx11_pm4.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ_DIR)/gfx11_gfx.o: src/pm4/gfx11_gfx.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_planner.o: src/planner/ninpia_planner.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/mtlb_parser.o: $(AIR_ROOT)/src/mtlb_parser.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/bitcode_reader.o: $(AIR_ROOT)/src/bitcode_reader.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/air_metadata.o: $(AIR_ROOT)/src/air_metadata.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/air_to_nir.o: $(AIR_ROOT)/src/air_to_nir.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_shader_cache.o: src/compiler/ninpia_shader_cache.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_aco_pipeline.o: src/compiler/ninpia_aco_pipeline.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_aco_gfx.o: src/compiler/ninpia_aco_gfx.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_ds_layout.o: src/compiler/ninpia_ds_layout.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@
$(OBJ_DIR)/ninpia_color_layout.o: src/compiler/ninpia_color_layout.cpp | $(OBJ_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(OBJ_DIR)/NinpiaMTLDevice.o: src/frontend/NinpiaMTLDevice.mm src/frontend/NinpiaMTLInternal.h | $(OBJ_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@
$(OBJ_DIR)/NinpiaMTLResources.o: src/frontend/NinpiaMTLResources.mm src/frontend/NinpiaMTLInternal.h | $(OBJ_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@
$(OBJ_DIR)/NinpiaMTLPipeline.o: src/frontend/NinpiaMTLPipeline.mm src/frontend/NinpiaMTLInternal.h | $(OBJ_DIR)
	$(CXX) $(OBJCXXFLAGS) $(AIR_INCS) -c $< -o $@
$(OBJ_DIR)/NinpiaMTLIO.o: src/frontend/NinpiaMTLIO.mm src/frontend/NinpiaMTLInternal.h | $(OBJ_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@
$(OBJ_DIR)/NinpiaMTLCommand.o: src/frontend/NinpiaMTLCommand.mm src/frontend/NinpiaMTLInternal.h | $(OBJ_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

bundle: $(OUT_BIN)

$(OUT_BIN): $(FRONTEND_OBJS) $(CORE_OBJS) $(COMPILER_OBJS) src/frontend/NinpiaMTLDriver_Info.plist | $(OBJ_DIR)
ifndef MESA_ACO_BUILD
	$(error Mesa 26.2 static NIR/ACO/Addrlib not found ($(MESA_ACO_MK)). Run 'make deps' from repo root or pass MESA_ACO_MK=...)
endif
	@mkdir -p $(OUT_BUNDLE)/Contents/MacOS
	$(CXX) -bundle -arch x86_64 -mmacosx-version-min=15.0 -fobjc-arc \
		-Wl,-exported_symbol,_OBJC_CLASS_\$$_NinpiaMTLDevice \
		-Wl,-exported_symbol,_OBJC_METACLASS_\$$_NinpiaMTLDevice \
		$(FRONTEND_OBJS) $(CORE_OBJS) $(COMPILER_OBJS) \
		$(MESA_ACO_LIBS) $(BUNDLE_FW) -o $@
	cp src/frontend/NinpiaMTLDriver_Info.plist $(OUT_PLIST)
	plutil -lint $(OUT_PLIST) >/dev/null
	codesign --force --sign - $(OUT_BUNDLE) >/dev/null
	codesign --verify --strict $(OUT_BUNDLE)
	@echo "built $(OUT_BUNDLE)"

$(OBJ_DIR)/test_va_alloc: src/backend/ninpia_va_alloc.c src/backend/ninpia_transport.c tests/test_va_alloc.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) src/backend/ninpia_va_alloc.c src/backend/ninpia_transport.c tests/test_va_alloc.c $(FRAMEWORKS) -o $@
$(OBJ_DIR)/test_transport_abi_unit: $(OBJ_DIR)/ninpia_va_alloc.o $(OBJ_DIR)/ninpia_transport.o $(OBJ_DIR)/ninpia_slab.o tests/test_transport_abi_unit.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(OBJ_DIR)/ninpia_va_alloc.o $(OBJ_DIR)/ninpia_transport.o $(OBJ_DIR)/ninpia_slab.o tests/test_transport_abi_unit.c $(FRAMEWORKS) -o $@
$(OBJ_DIR)/test_pm4_unit: src/pm4/gfx11_pm4.c tests/test_pm4_unit.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) src/pm4/gfx11_pm4.c tests/test_pm4_unit.c -o $@
$(OBJ_DIR)/test_gfx_pm4_unit: src/pm4/gfx11_pm4.c src/pm4/gfx11_gfx.c tests/test_gfx_pm4_unit.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) src/pm4/gfx11_pm4.c src/pm4/gfx11_gfx.c tests/test_gfx_pm4_unit.c -o $@
$(OBJ_DIR)/test_planner_unit: src/planner/ninpia_planner.c tests/test_planner_unit.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) src/planner/ninpia_planner.c tests/test_planner_unit.c -o $@
$(OBJ_DIR)/test_slab_unit: src/backend/ninpia_slab.c tests/test_slab_unit.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) src/backend/ninpia_slab.c tests/test_slab_unit.c -pthread -o $@
$(OBJ_DIR)/test_shader_cache_unit: src/compiler/ninpia_shader_cache.cpp tests/test_shader_cache_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) -Isrc src/compiler/ninpia_shader_cache.cpp tests/test_shader_cache_unit.cpp -o $@
$(OBJ_DIR)/test_ninpia_mem_policy_unit: tests/test_ninpia_mem_policy_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@
$(OBJ_DIR)/test_ninpia_cb_coalesce_policy_unit: tests/test_ninpia_cb_coalesce_policy_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@
$(OBJ_DIR)/test_ninpia_io_policy_unit: tests/test_ninpia_io_policy_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@
$(OBJ_DIR)/test_ninpia_waitq_policy_unit: tests/test_ninpia_waitq_policy_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@
$(OBJ_DIR)/test_ninpia_cache_dir_policy_unit: tests/test_ninpia_cache_dir_policy_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@
$(OBJ_DIR)/test_ninpia_msaa_policy_unit: tests/test_ninpia_msaa_policy_unit.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@
$(OBJ_DIR)/test_ninpia_htile_policy_unit: tests/test_ninpia_htile_policy_unit.cpp include/ninpia_metal/ninpia_htile_policy.h | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $< -o $@

test-unit: $(UNIT_BINS)
	@for t in $(UNIT_BINS); do $$t || exit 1; done

clean:
	rm -rf $(OBJ_DIR) $(OUT_BUNDLE)

ALL_DEPS := $(FRONTEND_OBJS:.o=.d) $(CORE_OBJS:.o=.d) $(COMPILER_OBJS:.o=.d) $(UNIT_BINS:=.d)
-include $(ALL_DEPS)
