CC ?= clang
PYTHON ?= python3
BUILD ?= build
UNAME_S := $(shell uname -s)

PLUGIN_ID := org.garnet.example.template-fg
BUNDLE_DIR := $(BUILD)/$(PLUGIN_ID).garnetfx

CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -fPIC -fvisibility=hidden -I../../sdk/include

ifeq ($(UNAME_S),Darwin)
LIB_EXT := dylib
SHARED_FLAGS := -dynamiclib -install_name @loader_path/libgarnet_template_fg.dylib
else
LIB_EXT := so
SHARED_FLAGS := -shared
endif

LIB_REL := Contents/MacOS/libgarnet_template_fg.$(LIB_EXT)
LIB_OUT := $(BUNDLE_DIR)/$(LIB_REL)
MANIFEST_OUT := $(BUNDLE_DIR)/Contents/manifest.json
PLIST_OUT := $(BUNDLE_DIR)/Contents/Info.plist

.PHONY: all bundle clean

all: bundle

bundle: $(LIB_OUT) $(MANIFEST_OUT) $(PLIST_OUT)

$(BUNDLE_DIR)/Contents/MacOS $(BUNDLE_DIR)/Contents/Resources:
	mkdir -p "$@"

$(LIB_OUT): template_fg_plugin.c ../../sdk/include/garnet_plugin_v1.h ../../sdk/include/garnet_framegen_v1.h | $(BUNDLE_DIR)/Contents/MacOS $(BUNDLE_DIR)/Contents/Resources
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SHARED_FLAGS) $< $(LDFLAGS) -o "$@"

$(PLIST_OUT): | $(BUNDLE_DIR)/Contents/MacOS
	printf '%s\n' \
		'<?xml version="1.0" encoding="UTF-8"?>' \
		'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
		'<plist version="1.0"><dict>' \
		'<key>CFBundleIdentifier</key><string>$(PLUGIN_ID)</string>' \
		'<key>CFBundleName</key><string>Garnet Reference Template Frame Generator</string>' \
		'<key>CFBundleShortVersionString</key><string>1.0.0</string>' \
		'<key>CFBundlePackageType</key><string>BNDL</string>' \
		'<key>CFBundleExecutable</key><string>libgarnet_template_fg.$(LIB_EXT)</string>' \
		'</dict></plist>' > "$@"

$(MANIFEST_OUT): $(LIB_OUT)
	$(PYTHON) -c 'import hashlib, json, sys; \
		lib_path, lib_rel, out_path, pid = sys.argv[1:5]; \
		h = hashlib.sha256(open(lib_path, "rb").read()).hexdigest(); \
		doc = { \
			"schema_version": 1, \
			"abi_version": 1, \
			"plugin_id": pid, \
			"display_name": "Garnet Reference Template Frame Generator", \
			"version": "1.0.0", \
			"vendor": "Garnet Project", \
			"library": lib_rel, \
			"sha256": h, \
			"interfaces": ["garnet.framegen.v1"], \
			"capabilities": ["engine_assisted", "color_only", "multi_frame", "fp16_hdr", "bgra8_sdr"] \
		}; \
		open(out_path, "w").write(json.dumps(doc, indent=2) + "\n")' \
		"$(LIB_OUT)" "$(LIB_REL)" "$@" "$(PLUGIN_ID)"

clean:
	rm -rf "$(BUILD)"
