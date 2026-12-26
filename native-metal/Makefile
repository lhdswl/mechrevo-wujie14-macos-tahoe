# PhxNativeMetal — Milestones 0 + 1 + 2 + 3 + 4 Makefile
# (macOS x86_64, minos 15.0, ZERO Vulkan / RADV / libnvmtl_translate / libLLVM)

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
RENDER_FW   := $(FRAMEWORKS) -framework IOSurface
BUNDLE_FW   := -framework Metal -framework Foundation -framework IOKit -framework IOSurface -framework CoreFoundation
APPS_FW     := $(BUNDLE_FW) -framework QuartzCore -framework CoreImage -framework CoreVideo -framework CoreGraphics

BUILD_DIR   := build
SRC_BACKEND := src/backend/phx_va_alloc.c src/backend/phx_transport.c
SRC_PM4     := src/pm4/gfx11_pm4.c
SRC_GFX     := src/pm4/gfx11_gfx.c
SRC_PLANNER := src/planner/phx_planner.c

AIR_ROOT    := third_party/air-to-nir
AIR_INCS    := -I$(AIR_ROOT)/include -I$(AIR_ROOT)/src
AIR_PARSE_SRC := $(AIR_ROOT)/src/mtlb_parser.cpp \
                 $(AIR_ROOT)/src/bitcode_reader.cpp \
                 $(AIR_ROOT)/src/air_metadata.cpp

-include ../build-cache/mesa-aco/mesa_aco.mk

ifdef MESA_ACO_BUILD
MESA_ISYS := $(patsubst -I%,-isystem %,$(MESA_ACO_INCLUDES))
COMPILER_FLAGS := $(CXXFLAGS) -DPHX_AIR_TARGET_AMD_ACO -DNM_AIR_HAS_MESA $(MESA_ACO_CFLAGS) $(MESA_ISYS) $(AIR_INCS)
COMPILER_OBJS := $(BUILD_DIR)/mtlb_parser.o \
                 $(BUILD_DIR)/bitcode_reader.o \
                 $(BUILD_DIR)/air_metadata.o \
                 $(BUILD_DIR)/air_to_nir.o \
                 $(BUILD_DIR)/phx_shader_cache.o \
                 $(BUILD_DIR)/phx_aco_pipeline.o \
                 $(BUILD_DIR)/phx_aco_gfx.o \
                 $(BUILD_DIR)/phx_ds_layout.o \
                 $(BUILD_DIR)/phx_color_layout.o
endif

.PHONY: all test-unit test-hw run-hw test-air-parse test-air-hw run-air-hw test-gfx-compile test-hw-render run-hw-render bundle nvmtl-bundle test-bundle test-m5b-apps test-m7c-ws run-bundle sweep-apps bench-ab clean

all: test-unit test-hw test-air-parse test-bundle test-m5b-apps test-m7c-ws $(if $(MESA_ACO_BUILD),test-air-hw test-gfx-compile test-hw-render bundle nvmtl-bundle)

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/test_va_alloc: $(SRC_BACKEND) tests/test_va_alloc.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) $(SRC_BACKEND) tests/test_va_alloc.c $(FRAMEWORKS) -o $@

$(BUILD_DIR)/test_pm4_unit: $(SRC_PM4) tests/test_pm4_unit.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) $(SRC_PM4) tests/test_pm4_unit.c -o $@

$(BUILD_DIR)/test_gfx_pm4_unit: $(SRC_PM4) $(SRC_GFX) tests/test_gfx_pm4_unit.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) $(SRC_PM4) $(SRC_GFX) tests/test_gfx_pm4_unit.c -o $@

$(BUILD_DIR)/test_planner_unit: $(SRC_PLANNER) tests/test_planner_unit.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) $(SRC_PLANNER) tests/test_planner_unit.c -o $@

$(BUILD_DIR)/test_slab_unit: src/backend/phx_slab.c tests/test_slab_unit.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) src/backend/phx_slab.c tests/test_slab_unit.c -pthread -o $@

$(BUILD_DIR)/test_hw_compute: $(SRC_BACKEND) $(SRC_PM4) tests/test_hw_compute.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SRC_BACKEND) $(SRC_PM4) tests/test_hw_compute.c $(FRAMEWORKS) -o $@

$(BUILD_DIR)/test_air_parse: $(AIR_PARSE_SRC) tests/test_air_parse.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(SANFLAGS) $(AIR_INCS) $(AIR_PARSE_SRC) tests/test_air_parse.cpp -lz -o $@

test-unit: $(BUILD_DIR)/test_va_alloc $(BUILD_DIR)/test_pm4_unit $(BUILD_DIR)/test_gfx_pm4_unit $(BUILD_DIR)/test_planner_unit $(BUILD_DIR)/test_slab_unit
	./$(BUILD_DIR)/test_va_alloc
	./$(BUILD_DIR)/test_pm4_unit
	./$(BUILD_DIR)/test_gfx_pm4_unit
	./$(BUILD_DIR)/test_planner_unit
	./$(BUILD_DIR)/test_slab_unit

test-air-parse: $(BUILD_DIR)/test_air_parse
	./$(BUILD_DIR)/test_air_parse

test-hw: $(BUILD_DIR)/test_hw_compute

run-hw: test-hw
	./$(BUILD_DIR)/test_hw_compute

$(BUILD_DIR)/test_bundle_mtlprobe: tests/test_bundle_mtlprobe.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(BUNDLE_FW) -framework MetalPerformanceShaders -o $@

test-bundle: $(BUILD_DIR)/test_bundle_mtlprobe

$(BUILD_DIR)/test_m5b_apps: tests/test_m5b_apps.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(APPS_FW) -o $@

test-m5b-apps: $(BUILD_DIR)/test_m5b_apps

$(BUILD_DIR)/test_m7c_windowserver: tests/test_m7c_windowserver.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(APPS_FW) -o $@

test-m7c-ws: $(BUILD_DIR)/test_m7c_windowserver

$(BUILD_DIR)/test_m9_features: tests/test_m9_features.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(APPS_FW) -o $@

test-m9: $(BUILD_DIR)/test_m9_features

$(BUILD_DIR)/test_coreimage_kernels: tests/test_coreimage_kernels.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(APPS_FW) -framework CoreImage -framework CoreGraphics -o $@

test-coreimage: $(BUILD_DIR)/test_coreimage_kernels

$(BUILD_DIR)/bench_radv_vs_native: tests/bench_radv_vs_native.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(APPS_FW) -o $@

bench-ab: $(BUILD_DIR)/bench_radv_vs_native

ifdef MESA_ACO_BUILD
$(BUILD_DIR)/mtlb_parser.o: $(AIR_ROOT)/src/mtlb_parser.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/bitcode_reader.o: $(AIR_ROOT)/src/bitcode_reader.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/air_metadata.o: $(AIR_ROOT)/src/air_metadata.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/air_to_nir.o: $(AIR_ROOT)/src/air_to_nir.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/phx_shader_cache.o: src/compiler/phx_shader_cache.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/phx_aco_pipeline.o: src/compiler/phx_aco_pipeline.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/phx_aco_gfx.o: src/compiler/phx_aco_gfx.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/phx_ds_layout.o: src/compiler/phx_ds_layout.cpp include/phx_metal/phx_ds_layout.h | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/phx_color_layout.o: src/compiler/phx_color_layout.cpp include/phx_metal/phx_color_layout.h | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) -c $< -o $@

$(BUILD_DIR)/phx_va_alloc.o: src/backend/phx_va_alloc.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/phx_transport.o: src/backend/phx_transport.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/phx_slab.o: src/backend/phx_slab.c include/phx_metal/phx_slab.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/gfx11_pm4.o: src/pm4/gfx11_pm4.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/gfx11_gfx.o: src/pm4/gfx11_gfx.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/phx_planner.o: src/planner/phx_planner.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/test_air_aco_hw: $(COMPILER_OBJS) $(BUILD_DIR)/phx_va_alloc.o $(BUILD_DIR)/phx_transport.o $(BUILD_DIR)/gfx11_pm4.o tests/test_air_aco_hw.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(AIR_INCS) tests/test_air_aco_hw.cpp $(COMPILER_OBJS) \
		$(BUILD_DIR)/phx_va_alloc.o $(BUILD_DIR)/phx_transport.o $(BUILD_DIR)/gfx11_pm4.o \
		$(MESA_ACO_LIBS) $(FRAMEWORKS) -o $@

$(BUILD_DIR)/test_gfx_compile_unit: $(COMPILER_OBJS) tests/test_gfx_compile_unit.cpp | $(BUILD_DIR)
	$(CXX) $(COMPILER_FLAGS) tests/test_gfx_compile_unit.cpp $(COMPILER_OBJS) \
		$(MESA_ACO_LIBS) -o $@

$(BUILD_DIR)/sweep_real_apps: $(COMPILER_OBJS) tests/sweep_real_apps.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(AIR_INCS) tests/sweep_real_apps.cpp $(COMPILER_OBJS) \
		$(MESA_ACO_LIBS) -o $@

sweep-apps: $(BUILD_DIR)/sweep_real_apps
	./$(BUILD_DIR)/sweep_real_apps

$(BUILD_DIR)/test_hw_render: $(COMPILER_OBJS) $(BUILD_DIR)/phx_va_alloc.o $(BUILD_DIR)/phx_transport.o $(BUILD_DIR)/gfx11_pm4.o $(BUILD_DIR)/gfx11_gfx.o $(BUILD_DIR)/phx_planner.o tests/test_hw_render.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(MESA_ISYS) $(AIR_INCS) tests/test_hw_render.cpp $(COMPILER_OBJS) \
		$(BUILD_DIR)/phx_va_alloc.o $(BUILD_DIR)/phx_transport.o $(BUILD_DIR)/gfx11_pm4.o \
		$(BUILD_DIR)/gfx11_gfx.o $(BUILD_DIR)/phx_planner.o \
		$(MESA_ACO_LIBS) $(RENDER_FW) -o $@

$(BUILD_DIR)/PhxMTLDevice.o: src/frontend/PhxMTLDevice.mm src/frontend/PhxMTLInternal.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(BUILD_DIR)/PhxMTLResources.o: src/frontend/PhxMTLResources.mm src/frontend/PhxMTLInternal.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(BUILD_DIR)/PhxMTLPipeline.o: src/frontend/PhxMTLPipeline.mm src/frontend/PhxMTLInternal.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $(AIR_INCS) -c $< -o $@

$(BUILD_DIR)/gen_builtin_metallibs: tools/gen_builtin_metallibs.mm | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) $< $(BUNDLE_FW) -o $@

src/frontend/phx_builtin_blit_metallibs.h: src/frontend/phx_blit_kernels.metal src/frontend/phx_blit_ext_kernels.metal | $(BUILD_DIR)/gen_builtin_metallibs
	./$(BUILD_DIR)/gen_builtin_metallibs src/frontend/phx_blit_kernels.metal src/frontend/phx_blit_ext_kernels.metal $@

$(BUILD_DIR)/PhxMTLCommand.o: src/frontend/PhxMTLCommand.mm src/frontend/PhxMTLInternal.h src/frontend/phx_builtin_blit_metallibs.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

FRONTEND_OBJS := $(BUILD_DIR)/PhxMTLDevice.o \
                 $(BUILD_DIR)/PhxMTLResources.o \
                 $(BUILD_DIR)/PhxMTLPipeline.o \
                 $(BUILD_DIR)/PhxMTLCommand.o

CORE_OBJS     := $(BUILD_DIR)/phx_va_alloc.o \
                 $(BUILD_DIR)/phx_transport.o \
                 $(BUILD_DIR)/phx_slab.o \
                 $(BUILD_DIR)/gfx11_pm4.o \
                 $(BUILD_DIR)/gfx11_gfx.o \
                 $(BUILD_DIR)/phx_planner.o

BUNDLE_DIR    := $(BUILD_DIR)/PhxNativeMTLDriver.bundle
BUNDLE_BIN    := $(BUNDLE_DIR)/Contents/MacOS/PhxNativeMTLDriver
BUNDLE_PLIST  := $(BUNDLE_DIR)/Contents/Info.plist

$(BUNDLE_BIN): $(FRONTEND_OBJS) $(CORE_OBJS) $(COMPILER_OBJS) src/frontend/PhxNativeMTLDriver_Info.plist | $(BUILD_DIR)
	@mkdir -p $(BUNDLE_DIR)/Contents/MacOS
	$(CXX) -bundle -arch x86_64 -mmacosx-version-min=15.0 -fobjc-arc \
		-Wl,-exported_symbol,_OBJC_CLASS_\$$_PhxMTLDevice \
		-Wl,-exported_symbol,_OBJC_METACLASS_\$$_PhxMTLDevice \
		$(FRONTEND_OBJS) $(CORE_OBJS) $(COMPILER_OBJS) \
		$(MESA_ACO_LIBS) $(BUNDLE_FW) -o $@
	cp src/frontend/PhxNativeMTLDriver_Info.plist $(BUNDLE_PLIST)
	codesign --force --sign - $(BUNDLE_DIR)
	codesign --verify --strict $(BUNDLE_DIR)

$(BUILD_DIR)/PhxNVMTLAlias.o: src/frontend/PhxNVMTLAlias.mm src/frontend/PhxMTLInternal.h | $(BUILD_DIR)
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

NVMTL_BUNDLE_DIR   := $(BUILD_DIR)/NVMTLDriver.bundle
NVMTL_BUNDLE_BIN   := $(NVMTL_BUNDLE_DIR)/Contents/MacOS/NVMTLDriver
NVMTL_BUNDLE_PLIST := $(NVMTL_BUNDLE_DIR)/Contents/Info.plist

$(NVMTL_BUNDLE_BIN): $(FRONTEND_OBJS) $(BUILD_DIR)/PhxNVMTLAlias.o $(CORE_OBJS) $(COMPILER_OBJS) src/frontend/PhxNVMTLDriver_Info.plist | $(BUILD_DIR)
	@mkdir -p $(NVMTL_BUNDLE_DIR)/Contents/MacOS
	$(CXX) -bundle -arch x86_64 -mmacosx-version-min=15.0 -fobjc-arc \
		-Wl,-exported_symbol,_OBJC_CLASS_\$$_NVMTLDevice \
		-Wl,-exported_symbol,_OBJC_METACLASS_\$$_NVMTLDevice \
		$(FRONTEND_OBJS) $(BUILD_DIR)/PhxNVMTLAlias.o $(CORE_OBJS) $(COMPILER_OBJS) \
		$(MESA_ACO_LIBS) $(BUNDLE_FW) -o $@
	cp src/frontend/PhxNVMTLDriver_Info.plist $(NVMTL_BUNDLE_PLIST)
	codesign --force --sign - $(NVMTL_BUNDLE_DIR)
	codesign --verify --strict $(NVMTL_BUNDLE_DIR)

bundle: $(BUNDLE_BIN)

nvmtl-bundle: $(NVMTL_BUNDLE_BIN)

run-bundle: bundle test-bundle
	./$(BUILD_DIR)/test_bundle_mtlprobe

test-air-hw: $(BUILD_DIR)/test_air_aco_hw

run-air-hw: test-air-hw
	./$(BUILD_DIR)/test_air_aco_hw

test-gfx-compile: $(BUILD_DIR)/test_gfx_compile_unit
	./$(BUILD_DIR)/test_gfx_compile_unit

test-hw-render: $(BUILD_DIR)/test_hw_render

run-hw-render: test-hw-render
	./$(BUILD_DIR)/test_hw_render
endif

clean:
	rm -rf $(BUILD_DIR)

-include $(wildcard $(BUILD_DIR)/*.d)
