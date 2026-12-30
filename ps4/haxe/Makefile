# Package metadata.
TITLE       := Friday Night Funkin
VERSION     := 1.00
TITLE_ID    := FNFN00002
CONTENT_ID  := IV0000-FNFN00002_00-HAXEPS4000000000

# Program id and system auth info from the OpenOrbis Piglet sample
# (samples/piglet/Makefile): the value flat_z documented as required to load
# Piglet with the permissions the compositor expects.
PAID        := 0x3800000000000035
AUTHINFO    := "000000000000000000000000001C004000FF000000000080000000000000000000000000000000000000008000400040000000000000008000000000000000080040FFFF000000F000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"

# Root vars
TOOLCHAIN   ?= $(OO_PS4_TOOLCHAIN)
PROJDIR     := out
NATIVE_DIR  := $(CURDIR)/native

# Haxe/hxcpp defines. "linux" selects the POSIX thread/semaphore implementation
# inside hxcpp; the C++ compiler still targets x86_64-pc-freebsd12-elf.
HAXE_DEFINES := -D toolchain=ps4 -D HXCPP_X86_64 -D HXCPP_M64 -D linux \
                -D OO_PS4_TOOLCHAIN=$(TOOLCHAIN) -D NATIVE_DIR=$(NATIVE_DIR)

# Binary assets shipped with the official toolchain sample. They are copied
# into the package tree so this project stays source-only in git.
SAMPLE_DIR  := $(TOOLCHAIN)/samples/hello_world
SCE_MODULES := sce_module/libc.prx sce_module/libSceFios2.prx

# Optional all-in-one bundling: set PIGLET_MODULES_DIR=/path/to/dir (or drop
# both .sprx files into ps4/haxe/sce_module/) to embed them inside /app0/sce_module/.
PIGLET_MODULES_DIR ?=
PIGLET_SPRX := sce_module/libScePigletv2VSH.sprx sce_module/libSceShaccVSH.sprx
ifneq ($(strip $(PIGLET_MODULES_DIR)),)
SCE_MODULES += $(PIGLET_SPRX)
else ifneq ($(and $(wildcard sce_module/libScePigletv2VSH.sprx),$(wildcard sce_module/libSceShaccVSH.sprx)),)
SCE_MODULES += $(PIGLET_SPRX)
endif

# The default target produces the installable PKG. Use `make elf` for a fast
# ELF-only build (useful when PkgTool.Core cannot run on the host).
all: $(CONTENT_ID).pkg

elf: $(PROJDIR)/Main

$(PROJDIR)/Main: $(wildcard src/*.hx) $(wildcard native/*) toolchain/ps4-toolchain.xml
	@mkdir -p $(@D)
	# Keep DWARF in the ELF artifact so PS4 crash addresses can be resolved to
	# hxcpp and native source locations with llvm-symbolizer.
	if [ -n "$(LIME_ELF)" ]; then \
		cp "$(LIME_ELF)" $@; \
	else \
		haxe -debug -cp src -main Main -cpp $(PROJDIR) $(HAXE_DEFINES); \
		cp $(PROJDIR)/Main-debug $@; \
	fi

GAME_ASSETS_DIR ?=

$(CONTENT_ID).pkg: pkg.gp4
	$(TOOLCHAIN)/bin/linux/PkgTool.Core pkg_build $< .

pkg.gp4: eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png sce_sys/pic0.png sce_sys/pic1.png $(SCE_MODULES)
	$(TOOLCHAIN)/bin/linux/create-gp4 -out $@ --content-id=$(CONTENT_ID) --files "$^"
	@if [ -n "$(GAME_ASSETS_DIR)" ]; then \
		python3 add_gp4_assets.py $@ "$(GAME_ASSETS_DIR)"; \
	fi

eboot.bin: $(PROJDIR)/Main
	$(TOOLCHAIN)/bin/linux/create-fself -in=$(PROJDIR)/Main -out=$(PROJDIR)/Main.oelf --eboot "eboot.bin" --paid $(PAID) --authinfo $(AUTHINFO)

# Entries mirror the OpenOrbis Piglet sample's param.sfo: CATEGORY gde, FORMAT
# obs and SYSTEM_VER 1020. The package already installs with the hello_world
# values, but this is the combination the Piglet sample and the working PS4
# ports ship.
sce_sys/param.sfo: Makefile
	@mkdir -p $(@D)
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_new $@
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gde'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ FORMAT --type Utf8 --maxsize 4 --value 'obs'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 1020
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'

# Copy the runtime modules and package metadata provided by the toolchain sample.
sce_sys/about/right.sprx: $(SAMPLE_DIR)/sce_sys/about/right.sprx
	@mkdir -p $(@D)
	cp $< $@

sce_sys/icon0.png: sce_sys_assets/icon0.png
	@mkdir -p $(@D)
	cp $< $@

sce_sys/pic0.png: sce_sys_assets/pic1.png
	@mkdir -p $(@D)
	cp $< $@

sce_sys/pic1.png: sce_sys_assets/pic1.png
	@mkdir -p $(@D)
	cp $< $@

sce_module/%.prx: $(SAMPLE_DIR)/sce_module/%.prx
	@mkdir -p $(@D)
	cp $< $@

ifneq ($(strip $(PIGLET_MODULES_DIR)),)
sce_module/%.sprx: $(PIGLET_MODULES_DIR)/%.sprx
	@mkdir -p $(@D)
	cp $< $@
endif

clean:
	rm -rf $(PROJDIR) $(CONTENT_ID).pkg pkg.gp4 eboot.bin sce_sys sce_module

.PHONY: all elf clean
