BUILD ?= build
JOBS ?= 4
VERSION ?= 0.1.0-dev
CMAKE_ARGS ?=
STATIC ?= 0

.PHONY: all deps native-deps test browser benchmark static image release
ifeq ($(STATIC),1)
openssl_env = PKG_CONFIG_PATH="$(abspath $(BUILD)/openssl-install/lib/pkgconfig)"
openssl_options = -DOPENSSL_ROOT_DIR=$(abspath $(BUILD)/openssl-install) -DOPENSSL_USE_STATIC_LIBS=ON -DVC_FULL_STATIC=ON -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON
openssl_target = $(BUILD)/openssl-install/lib/libssl.a
endif

all: deps $(openssl_target)
	$(openssl_env) cmake -S . -B "$(BUILD)/native" -DCMAKE_BUILD_TYPE=Release -DVC_DEPS="$(abspath $(BUILD)/_deps)" -DVC_VERSION="$(VERSION)" $(openssl_options) $(CMAKE_ARGS)
	cmake --build "$(BUILD)/native" --parallel "$(JOBS)"
	@stage=$$(mktemp "$(BUILD)/.videocalls.XXXXXXXX"); \
	trap 'rm -f "$$stage"' EXIT; \
	install -m 755 "$(BUILD)/native/videocalls" "$$stage" && mv -f "$$stage" "$(BUILD)/videocalls"

deps: native-deps
	sh scripts/fetch-deps.sh "$(BUILD)/_deps" scripts/effects.lock

native-deps:
	sh scripts/fetch-deps.sh "$(BUILD)/_deps"

$(BUILD)/openssl-install/lib/libssl.a: scripts/dependencies.lock | native-deps
	mkdir -p "$(BUILD)/openssl-build"
	cd "$(BUILD)/openssl-build" && ../_deps/openssl/Configure --prefix="$(abspath $(BUILD)/openssl-install)" --libdir=lib no-shared no-module no-dso no-tests no-apps no-docs
	env -u MAKEFLAGS -u MFLAGS -u VERSION $(MAKE) -C "$(BUILD)/openssl-build" -j "$(JOBS)" build_libs
	env -u MAKEFLAGS -u MFLAGS -u VERSION $(MAKE) -C "$(BUILD)/openssl-build" install_dev

test: all
	ctest --test-dir "$(BUILD)/native" --output-on-failure
	node --test tests/sdk.test.mjs
	sh tests/install.sh

browser: all
	npm ci
	node tests/browser.mjs "$(BUILD)/videocalls"

benchmark: all
	npm ci
	node tests/benchmark.mjs

static:
	$(MAKE) all STATIC=1 BUILD="$(BUILD)/static" VERSION="$(VERSION)" JOBS="$(JOBS)"

image:
	docker build --build-arg VERSION="$(VERSION)" -t videocalls:"$(VERSION)" .

release:
	sh scripts/release.sh "$(name)"
