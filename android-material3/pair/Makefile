# The pinned ai-ci Makefile owns the ABI, NDK headers and ICK driver flags.
ROOT := $(CURDIR)/build
include $(ROOT)/ai-ci/ick-android/Makefile
OUT := $(ROOT)/$(ABI)
SO := $(ROOT)/jni/$(ABI)/libfcdraw.so
ARCHIVE := $(ROOT)/archives/ick-android-$(ABI)-stage.tar.gz
SHA_armeabi-v7a := a8df3ba33fd78514b7fd009c75d2d62c04c8b8e1b209908e10b0b22337b0d40f
SHA_x86_64 := 68e21bafb78f34c578ce678d39040799c5a30ca2fd8baed2ea5e87f920624b17

.PHONY: restore draw
restore:
	printf '%s  %s\n' "$(SHA_$(ABI))" "$(ARCHIVE)" | sha256sum -c -
	$(MAKE) -f "$(ROOT)/ai-ci/ick-android/Makefile" restore-stage ICK_ARCHIVE="$(ARCHIVE)"

draw:
	test "$$("$(ICK_COMPILER)" -dumpmachine)" = "$(GNU_TARGET)"
	mkdir -p "$(OUT)" "$(dir $(SO))"
	sed -n '94,152p' "$(ROOT)/native/android/native_activity.c" > "$(OUT)/fc-d1.inc"
	printf '%s  %s\n' d4488e083b6045105f7b7a9dcf5131c45bc453b78c36bb07be88c120a5157687 "$(OUT)/fc-d1.inc" | sha256sum -c -
	"$(ICK_COMPILER)" $(ICK_NDK_FLAGS) -D__ANDROID_API__=26 -D__ANDROID_MIN_SDK_VERSION__=26 \
	  -std=c11 -O2 -Wall -Wextra -Werror -fPIC -I"$(OUT)" -S pair.c -o "$(OUT)/pair.s"
	"$(NDK_CC)" $(TARGET_FLAGS) -fPIC -c "$(OUT)/pair.s" -o "$(OUT)/pair.o"
	"$(NDK_CC)" -shared -Wl,--no-undefined,-z,max-page-size=16384,-soname,libfcdraw.so -s "$(OUT)/pair.o" -o "$(SO)"
	"$(NDK_READELF)" -Ws "$(SO)" | grep 'Java_org_isomorphisms_fastchat_material3_NativeDraw_render'
	"$(NDK_READELF)" -h "$(SO)" | grep '$(ELF_MACHINE)'
	sha256sum "$(ICK_COMPILER)" "$$("$(ICK_COMPILER)" -print-prog-name=cc1)" "$(OUT)/fc-d1.inc" "$(SO)" > "$(OUT)/draw.sha256"
	cat "$(OUT)/draw.sha256"
