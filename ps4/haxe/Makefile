# Package metadata.
TITLE       := FNF PS4 Haxe
VERSION     := 1.00
TITLE_ID    := FNFN00002
CONTENT_ID  := IV0000-FNFN00002_00-HAXEPS4000000000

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

$(CONTENT_ID).pkg: pkg.gp4
	$(TOOLCHAIN)/bin/linux/PkgTool.Core pkg_build $< .

pkg.gp4: eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png $(SCE_MODULES)
	$(TOOLCHAIN)/bin/linux/create-gp4 -out $@ --content-id=$(CONTENT_ID) --files "$^"

eboot.bin: $(PROJDIR)/Main
	$(TOOLCHAIN)/bin/linux/create-fself -in=$(PROJDIR)/Main -out=$(PROJDIR)/Main.oelf --eboot "eboot.bin" --paid 0x3800000000000011

sce_sys/param.sfo: Makefile
	@mkdir -p $(@D)
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_new $@
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gd'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
	$(TOOLCHAIN)/bin/linux/PkgTool.Core sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'

# Copy the runtime modules and package metadata provided by the toolchain sample.
sce_sys/about/right.sprx: $(SAMPLE_DIR)/sce_sys/about/right.sprx
	@mkdir -p $(@D)
	cp $< $@

sce_sys/icon0.png: $(SAMPLE_DIR)/sce_sys/icon0.png
	@mkdir -p $(@D)
	cp $< $@

sce_module/%.prx: $(SAMPLE_DIR)/sce_module/%.prx
	@mkdir -p $(@D)
	cp $< $@

clean:
	rm -rf $(PROJDIR) $(CONTENT_ID).pkg pkg.gp4 eboot.bin sce_sys sce_module

.PHONY: all elf clean
