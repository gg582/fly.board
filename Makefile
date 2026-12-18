# Compiler and Flags
CC ?= gcc

# Detect OS
UNAME_S := $(shell uname -s)

# CWIST Paths (Source root or Installed prefix). The source root defaults to a
# cwist checkout next to this repository; override with CWIST_ROOT=... or let
# the installed-prefix fallback below take over when no built tree is found.
FLYBOARD_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
CWIST_ROOT ?= $(abspath $(FLYBOARD_DIR)/../cwist)
CWIST_PREFIX ?= /usr/local

# Homebrew / Linuxbrew fallback: the c4punks/cwist tap formula (see the
# homebrew-cwist repository) runs cwist's `make install PREFIX=<keg>`, so the
# keg holds lib/libcwist.a, lib/cwist/*.a, include/cwist and include/cwist/vendor
# just like a /usr/local install. When neither a ../cwist source tree nor
# $(CWIST_PREFIX)/lib/libcwist.a exists, use the keg through its stable
# <brew prefix>/opt/cwist link (it survives `brew upgrade`, unlike the Cellar
# path). brew is resolved from PATH first, then from the standard install
# locations (Linuxbrew system/user, Apple Silicon, Intel macOS), so
# non-interactive SSH shells without brew on PATH still work; the opt links
# are probed directly as well in case brew itself cannot run. An explicit
# CWIST_PREFIX from the command line or environment always wins.
BREW_LOCATIONS := /home/linuxbrew/.linuxbrew $(HOME)/.linuxbrew /opt/homebrew /usr/local
ifeq ($(wildcard $(CWIST_ROOT)/libcwist.a),)
    ifeq ($(filter command line environment environment-overridden,$(origin CWIST_PREFIX)),)
        ifeq ($(wildcard $(CWIST_PREFIX)/lib/libcwist.a),)
            BREW_BIN := $(firstword $(shell command -v brew 2>/dev/null) $(wildcard $(addsuffix /bin/brew,$(BREW_LOCATIONS))))
            BREW_PREFIX := $(if $(BREW_BIN),$(shell "$(BREW_BIN)" --prefix 2>/dev/null))
            BREW_CWIST_CANDIDATES := $(if $(BREW_PREFIX),$(BREW_PREFIX)/opt/cwist $(BREW_PREFIX)) \
                                     $(addsuffix /opt/cwist,$(BREW_LOCATIONS))
            BREW_CWIST := $(firstword $(foreach d,$(BREW_CWIST_CANDIDATES),$(if $(wildcard $(d)/lib/libcwist.a),$(d))))
            ifneq ($(BREW_CWIST),)
                CWIST_PREFIX := $(BREW_CWIST)
            endif
        endif
    endif
endif

ifeq ($(wildcard $(CWIST_ROOT)/libcwist.a),)
    CWIST_LIB = $(CWIST_PREFIX)/lib/libcwist.a
    CWIST_DEPS_DIR = $(CWIST_PREFIX)/lib/cwist
    CWIST_DEPS = $(wildcard $(CWIST_DEPS_DIR)/libusrsctp.a) \
                 $(CWIST_DEPS_DIR)/libnats_static.a \
                 $(CWIST_DEPS_DIR)/libttak.a \
                 $(CWIST_DEPS_DIR)/libcjson.a \
                 $(CWIST_DEPS_DIR)/liburiparser.a \
                 $(CWIST_DEPS_DIR)/liblsquic.a \
                 $(CWIST_DEPS_DIR)/libssl.a \
                 $(CWIST_DEPS_DIR)/libcrypto.a
    CWIST_INCLUDES = -I$(CWIST_PREFIX)/include \
                     -I$(CWIST_PREFIX)/include/cwist \
                     -I$(CWIST_PREFIX)/include/cwist/vendor \
                     -I$(CWIST_PREFIX)/include/cwist/vendor/cjson \
                     -I$(CWIST_PREFIX)/include/cwist/vendor/lsquic
else
    CWIST_LIB = $(CWIST_ROOT)/libcwist.a
    CWIST_DEPS = $(wildcard $(CWIST_ROOT)/lib/usrsctp/build/usrsctplib/libusrsctp.a) \
                 $(CWIST_ROOT)/lib/cnats/build/lib/libnats_static.a \
                 $(CWIST_ROOT)/lib/libttak/lib/libttak.a \
                 $(CWIST_ROOT)/lib/cjson/libcjson.a \
                 $(CWIST_ROOT)/lib/uriparser/build/liburiparser.a \
                 $(CWIST_ROOT)/lib/lsquic/build/src/liblsquic/liblsquic.a \
                 $(CWIST_ROOT)/lib/boringssl/build/libssl.a \
                 $(CWIST_ROOT)/lib/boringssl/build/libcrypto.a
    CWIST_INCLUDES = -I$(CWIST_ROOT)/include \
                     -I$(CWIST_ROOT)/lib \
                     -I$(CWIST_ROOT)/lib/boringssl/include \
                     -I$(CWIST_ROOT)/lib/cjson \
                     -I$(CWIST_ROOT)/lib/libttak/include \
                     -I$(CWIST_ROOT)/lib/uriparser/include \
                     -I$(CWIST_ROOT)/lib/cnats/src \
                     -I$(CWIST_ROOT)/lib/lsquic/include \
                     -I$(CWIST_ROOT)/lib/sqlite3 \
                     -I$(CWIST_ROOT)/lib/multipart-parser-c
endif

# An installed cwist (Homebrew bottle, /usr/local) is usually built with
# -flto, and GCC only links LTO bytecode written by its own major version
# ("bytecode stream ... generated with LTO version 13.1 instead of the
# expected 14.0"). When the archive carries LTO sections from another GCC
# major and a matching gcc-<major> is installed, build with that compiler.
# Only a generic cc/gcc is swapped; a specific compiler or a CC given on the
# make command line always wins.
ifeq ($(wildcard $(CWIST_ROOT)/libcwist.a),)
    ifeq ($(filter-out command line,$(origin CC))$(filter cc gcc,$(CC)),$(origin CC)$(CC))
        CWIST_LTO_GCC := $(shell grep -aqF '.gnu.lto_' '$(CWIST_LIB)' 2>/dev/null && grep -aoE -m1 'GCC: [^[:cntrl:]]+' '$(CWIST_LIB)' | sed 's/.* //;s/\..*//')
        HOST_GCC := $(shell $(CC) -dumpversion 2>/dev/null | cut -d. -f1)
        ifneq ($(CWIST_LTO_GCC),)
            ifneq ($(CWIST_LTO_GCC),$(HOST_GCC))
                ifneq ($(shell command -v gcc-$(CWIST_LTO_GCC) 2>/dev/null),)
                    CC := gcc-$(CWIST_LTO_GCC)
                endif
            endif
        endif
    endif
endif

# Third Party Dependencies
MD4C_DIR := third_party/md4c
MD4C_LIB := $(MD4C_DIR)/build/libmd4c_example.a
MD4C_OBJS := $(MD4C_DIR)/build/md4c.o $(MD4C_DIR)/build/md4c-html.o $(MD4C_DIR)/build/entity.o

MULTIPART_DIR := third_party/multipart-parser-c
LIBMAGIC_DIR := third_party/file
LIBMAGIC_A := $(LIBMAGIC_DIR)/src/.libs/libmagic.a

# Pkg-config flags and libraries
CURL_CFLAGS := $(shell pkg-config --cflags libcurl 2>/dev/null)
NGHTTP2_CFLAGS := $(shell pkg-config --cflags libnghttp2 2>/dev/null)
BROTLI_CFLAGS := $(shell pkg-config --cflags libbrotlienc libbrotlicommon libbrotlidec 2>/dev/null)
WEBP_CFLAGS := $(shell pkg-config --cflags libwebp libwebpmux 2>/dev/null)

CURL_LIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
NGHTTP2_LIBS := $(shell pkg-config --libs libnghttp2 2>/dev/null || echo -lnghttp2)
BROTLI_LIBS := $(shell pkg-config --libs libbrotlienc libbrotlicommon libbrotlidec 2>/dev/null || echo -lbrotlienc -lbrotlicommon -lbrotlidec)
WEBP_LIBS := $(shell pkg-config --libs libwebp libwebpmux 2>/dev/null)
ifeq ($(strip $(WEBP_LIBS)),)
WEBP_LIBS = -lwebp -lwebpmux
endif
ifneq ($(strip $(WEBP_LIBS)),)
WEBP_CFLAGS += -DHAVE_WEBP
endif
ZSTD_LIBS := $(shell pkg-config --libs libzstd 2>/dev/null)
ifeq ($(strip $(ZSTD_LIBS)),)
ZSTD_LIBS = -lzstd
endif
# OpenSSL: cwist's BoringSSL archives leave unresolved SSL/crypto symbols on
# some toolchains; system libssl/libcrypto satisfy them. Harmless when the
# symbols are already resolved (static libs dedupe at link time).
SSL_LIBS := $(shell pkg-config --libs openssl 2>/dev/null || echo -lssl -lcrypto)

# MeCab: Korean morphological analyzer for the FTS5 search tokenizer
# (src/db/fts5_mecab_tokenizer.c). Optional: without libmecab-dev the build
# falls back to the built-in trigram tokenizer (HAVE_MECAB unset).
MECAB_LIBS := $(shell pkg-config --libs mecab 2>/dev/null)
ifeq ($(strip $(MECAB_LIBS)),)
MECAB_LIBS = -lmecab
endif
ifeq ($(shell pkg-config --exists mecab 2>/dev/null && echo 1 || ls /usr/include/mecab.h /usr/local/include/mecab.h 2>/dev/null | head -1),)
MECAB_LIBS =
endif
ifneq ($(strip $(MECAB_LIBS)),)
MECAB_CFLAGS := $(shell pkg-config --cflags mecab 2>/dev/null) -DHAVE_MECAB
endif

# Common flags & defines matching cwist buildchain
COMMON_DEFINES = -D_GNU_SOURCE -D_XOPEN_SOURCE=700 -D_REENTRANT -DSQLITE_ENABLE_DESERIALIZE -DSQLITE_ENABLE_FTS5
COMMON_WARNINGS = -Wall -Wextra -pthread -fPIC
# Match cwist's GCC_STACK_FLAGS (-Ofast -g).  The FP audit found no NaN/Inf
# or signed-zero dependencies (media_preview guards src_h > 0, image_contrast
# uses only finite pow()/threshold heuristics), so -ffast-math is safe here.
OPT_FLAGS = -Ofast -g -march=native -mtune=native -fno-plt -fomit-frame-pointer

CFLAGS := $(OPT_FLAGS) $(COMMON_WARNINGS) $(COMMON_DEFINES) \
          -Iinclude \
          -Isrc \
          $(CWIST_INCLUDES) \
          -I$(MD4C_DIR)/src \
          -I$(MULTIPART_DIR) \
          -Ithird_party/stb \
          -Ithird_party/file/src \
          $(CURL_CFLAGS) $(NGHTTP2_CFLAGS) $(BROTLI_CFLAGS) $(WEBP_CFLAGS) $(MECAB_CFLAGS)

ifeq ($(UNAME_S),Linux)
    CFLAGS += -DCWIST_OS_LINUX
endif
ifeq ($(UNAME_S),Darwin)
    CFLAGS += -DCWIST_OS_BSD -D_DARWIN_C_SOURCE
endif
ifeq ($(UNAME_S),FreeBSD)
    CFLAGS += -DCWIST_OS_BSD -D_DEFAULT_SOURCE
endif

EXTRA_CFLAGS ?= -D_GNU_SOURCE
CFLAGS += $(EXTRA_CFLAGS)

ifeq ($(DEBUG),1)
CFLAGS += -DDEBUG=1 -g
endif

LDFLAGS := -L$(CWIST_PREFIX)/lib \
           -Wl,-rpath,$(CWIST_PREFIX)/lib \
           -Wl,--wrap=cwist_http_send_response \
           -Wl,--wrap=cwist_https_send_response

# A Homebrew keg (<brew prefix>/opt/cwist) holds only cwist itself; the
# formulae next to it (openssl, curl, brotli, zstd, ...) live under
# <brew prefix>/lib, which a whole-prefix CWIST_PREFIX used to put on the
# library path implicitly. Keep it searchable, and resolvable at run time.
CWIST_BREW_ROOT := $(patsubst %/opt/cwist,%,$(filter %/opt/cwist,$(CWIST_PREFIX)))
ifneq ($(CWIST_BREW_ROOT),)
    # Their headers too: pkg-config finds them only with brew on PATH, which a
    # systemd unit does not have. Searched last, so cwist's own copies win.
    CFLAGS += -idirafter $(CWIST_BREW_ROOT)/include
    LDFLAGS += -L$(CWIST_BREW_ROOT)/lib -Wl,-rpath,$(CWIST_BREW_ROOT)/lib
endif

LIBS := $(CWIST_LIB) \
        $(CWIST_DEPS) \
        $(MD4C_LIB) \
        $(LIBMAGIC_A) \
        $(CURL_LIBS) \
        $(NGHTTP2_LIBS) \
        $(BROTLI_LIBS) \
        $(WEBP_LIBS) \
        $(ZSTD_LIBS) \
        $(SSL_LIBS) \
        $(MECAB_LIBS) \
        -pthread -ldl -lm -lstdc++ -lz

SRCS := src/main.c \
        src/db/db.c src/db/db_sync.c src/db/db_sync_anti_entropy.c src/db/db_portability.c src/db/moderation.c src/db/user.c src/db/board.c src/db/board_tree.c src/db/post.c src/db/file.c src/db/comment.c src/db/notification.c src/db/vote.c src/db/tag.c src/db/search.c src/db/fts5_mecab_tokenizer.c src/db/report.c src/db/pqc_keys.c src/db/series.c src/db/sql_escape.c src/db/orm.c src/db/db_email.c src/db/guestbook.c src/db/subscriber.c src/db/revision.c src/db/social.c \
        src/auth/auth.c src/auth/totp.c src/auth/post_unlock.c \
        src/audit/audit.c \
        src/crypto/fly_crypto.c \
        src/wasm_host/tasfa_crypto_wasm.c \
        src/render/theme/theme.c src/render/theme/rules.c src/render/theme/json.c src/render/theme/css.c src/render/theme/custom.c \
        src/render/render_common.c src/render/render_page.c src/render/render_md.c src/render/render_auth.c src/render/render_profile.c src/render/render_post.c src/render/render_board.c src/render/render_admin.c src/render/render_appearance.c src/render/render_file.c src/render/render_notifications.c src/render/render_mail.c src/render/render_guestbook.c src/render/render_moderation.c src/render/render_social.c \
        src/handlers/handlers.c src/handlers/home.c src/handlers/blog.c src/handlers/report.c src/handlers/auth.c src/handlers/board.c src/handlers/post.c src/handlers/comment.c src/handlers/realtime.c src/handlers/notifications.c src/handlers/file.c src/handlers/mail.c src/handlers/guestbook.c src/handlers/subscribe.c src/handlers/privacy.c src/handlers/tasfa/common.c src/handlers/tasfa/crypto.c src/handlers/tasfa/queue.c src/handlers/tasfa/cache.c src/handlers/tasfa/session.c src/handlers/tasfa/scheduler.c src/handlers/tasfa/htp.c src/handlers/tasfa/upload.c src/handlers/tasfa/download.c src/handlers/tasfa/asset.c src/handlers/admin.c src/handlers/appearance.c src/handlers/api.c src/handlers/moderation.c src/handlers/social.c \
        src/utils/utils.c \
        src/utils/cache.c \
        src/utils/privacy.c \
        src/utils/post_schedule.c \
        src/utils/spam_guard.c \
        src/utils/aho_moderation.c \
        src/utils/moderation_filter.c \
        src/utils/traffic_guard.c \
        src/utils/ipban.c \
        src/tools/backup.c \
        src/tools/backup_schedule.c \
        src/utils/reqshare.c \
        src/utils/tcp_cork_wrap.c \
        src/utils/legal.c \
        src/utils/stb_image_impl.c \
        src/utils/image_contrast.c \
        src/utils/image_size.c \
        src/utils/image_inline.c \
        src/utils/image_invert.c \
        src/utils/media_preview.c \
        src/utils/acme_challenge.c \
        src/utils/cert_renewal.c \
        src/utils/self_probe.c \
        src/utils/email.c \
        src/utils/s3_client.c \
        src/utils/font_fetch.c \
        src/realtime/realtime.c \
        src/nats/fly_nats.c src/nats/moderation.c \
        src/core/log.c \
        third_party/qrcodegen/qrcodegen.c \
        src/config/config.c \
        src/config/write_policy.c \
        src/engine/pool.c \
        src/engine/nats.c \
        src/engine/db.c \
        src/engine/flywire.c \
        src/engine/flywire_cluster.c \
        src/engine/flywire_status.c \
        src/engine/flywire_sync.c \
        src/engine/forkgate.c \
        src/engine/refresh.c \
        src/engine/community.c \
        src/engine/settings.c \
        src/engine/routes.c \
        src/engine/async_route.c \
        src/engine/bdr.c \
        src/engine/warmup.c

OBJS := $(SRCS:.c=.o)

TARGET := fly_board

.PHONY: all clean distclean deps prepare_assets check-render check-multipart test autoupdate check-autoupdate

all: deps $(TARGET) mail-tools autoupdate

autoupdate: fly-autoupdate

fly-autoupdate: src/tools/autoupdate.c
	$(CC) -std=c17 -O2 -Wall -Wextra -o $@ $<

fly-autoupdate.new: src/tools/autoupdate.c
	$(CC) -std=c17 -O2 -Wall -Wextra -o $@ $<

deps: $(MD4C_LIB) $(LIBMAGIC_A) prepare_assets

prepare_assets: tools/prepare_assets.py
	python3 tools/prepare_assets.py

$(LIBMAGIC_A):
	cd $(LIBMAGIC_DIR) && if [ ! -f configure ]; then autoreconf -fi; fi
	cd $(LIBMAGIC_DIR) && ./configure --disable-shared --enable-static --disable-zstdlib --disable-xzlib --disable-bzlib --quiet
	$(MAKE) -C $(LIBMAGIC_DIR) clean
	$(MAKE) -C $(LIBMAGIC_DIR) -j$(shell nproc 2>/dev/null || echo 1)

$(MD4C_DIR):
	git clone --depth 1 https://github.com/mity/md4c.git $(MD4C_DIR)

$(MD4C_DIR)/build:
	mkdir -p $(MD4C_DIR)/build

$(MD4C_DIR)/build/md4c.o: $(MD4C_DIR) $(MD4C_DIR)/build
	$(CC) $(CFLAGS) -c $(MD4C_DIR)/src/md4c.c -o $@

$(MD4C_DIR)/build/md4c-html.o: $(MD4C_DIR) $(MD4C_DIR)/build
	$(CC) $(CFLAGS) -c $(MD4C_DIR)/src/md4c-html.c -o $@

$(MD4C_DIR)/build/entity.o: $(MD4C_DIR) $(MD4C_DIR)/build
	$(CC) $(CFLAGS) -c $(MD4C_DIR)/src/entity.c -o $@

$(MD4C_LIB): $(MD4C_OBJS)
	ar rcs $@ $(MD4C_OBJS)

src/crypto/fly_crypto.o: src/crypto/fly_crypto.c
	$(CC) $(CFLAGS) -DFLY_NO_PQC -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# Auto-generated header dependencies: struct layout changes (e.g. config.h)
# must rebuild every consumer, not just the files edited in the same commit.
-include $(OBJS:.o=.d)

# The static handler serves *.min.js when it exists, so a stale min file
# silently ships old client code. Regenerate minified siblings from their
# sources before linking; fall back to a plain copy when no minifier is
# installed (feature-correct, just uncompressed).
MINJS := $(patsubst %.js,%.min.js,$(filter-out %.min.js,$(wildcard public/js/*.js)))

minjs: $(MINJS)

public/js/%.min.js: public/js/%.js
	@if command -v terser >/dev/null 2>&1; then terser $< -c -m -o $@; \
	elif command -v uglifyjs >/dev/null 2>&1; then uglifyjs $< -c -m -o $@; \
	else cp $< $@; fi

# Relink when the cwist archive changes (e.g. after `brew upgrade cwist`).
$(TARGET): minjs $(OBJS) $(MD4C_LIB) $(LIBMAGIC_A) $(CWIST_LIB)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS) $(LIBS)

setup:
	mkdir -p data

# Markdown renderer regression tests.
RENDER_TEST_SRCS := tests/stubs/g_config.c src/render/render_md.c src/utils/image_size.c src/utils/stb_image_impl.c
RENDER_TESTS := tests/test_render_md_video tests/test_render_md_blocks tests/test_render_md_iframe tests/test_render_md_tikz \
                tests/test_render_theme tests/test_render_totp tests/test_render_appearance
THEME_TEST_OBJS := src/render/theme/theme.o src/render/theme/json.o src/render/theme/css.o src/render/theme/rules.o src/render/theme/custom.o

tests/test_render_theme: tests/test_render_theme.c tests/stubs/render_test_stubs.c $(THEME_TEST_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

tests/test_render_%: tests/test_render_%.c $(RENDER_TEST_SRCS) $(MD4C_OBJS)
	$(CC) $(CFLAGS) -Ithird_party/stb -o $@ $^ $(LDFLAGS) $(LIBS)

tests/render_file: tests/render_file.c $(RENDER_TEST_SRCS) $(MD4C_OBJS)
	$(CC) $(CFLAGS) -Ithird_party/stb -o $@ $^ $(LDFLAGS) $(LIBS)

check-render: $(RENDER_TESTS) minjs
	@for t in $(RENDER_TESTS); do $$t || exit 1; done

# Deterministic RSS-growth regression test: calls render_markdown_to_html()
# in a short warm-up batch then a much larger batch and fails if RSS keeps
# climbing beyond a small per-call tolerance. See tests/test_leak_loop.c.
tests/test_leak_loop: tests/test_leak_loop.c $(RENDER_TEST_SRCS) $(MD4C_OBJS)
	$(CC) $(CFLAGS) -Ithird_party/stb -o $@ $^ $(LDFLAGS) $(LIBS)

LEAK_LOOP_WARMUP_ITERS ?= 2000
LEAK_LOOP_MAIN_ITERS ?= 200000
LEAK_LOOP_MAX_KB_PER_1K ?= 16

.PHONY: check-leak-loop
check-leak-loop: tests/test_leak_loop
	./tests/test_leak_loop $(LEAK_LOOP_WARMUP_ITERS) $(LEAK_LOOP_MAIN_ITERS) $(LEAK_LOOP_MAX_KB_PER_1K)

# Multipart parser regression tests.
# Excluded:
#  - tests/test_mp_init.c    dereferences the multipart_parser struct, which
#                            is opaque in the current parser headers.
#  - tests/test_multipart.c  builds, but its assertions are stale: it expects
#                            field data without the trailing CRLF, while the
#                            current multipart_parse keeps it.
MP_TESTS := tests/test_mp_dash tests/test_mp_file tests/test_mp_raw tests/test_mp_real \
            tests/test_multipart_debug

tests/test_mp_%: tests/test_mp_%.c $(MULTIPART_DIR)/multipart_parser.c
	$(CC) $(CFLAGS) -o $@ $^

# utils.c transitively needs db/media/s3 symbols, so link the whole server
# object set (minus main.o) the same way $(TARGET) does.
SERVER_OBJS := $(filter-out src/main.o,$(OBJS))

tests/test_render_totp: tests/test_render_totp.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_render_appearance: tests/test_render_appearance.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

# Mail stack helpers (Dovecot checkpassword, Postfix pipe delivery agent,
# alias map builder). Each links the full server object set so db/auth/utils
# symbols resolve exactly as they do in $(TARGET).
MAIL_TOOLS := mail-verify mail-import mail-alias-build

mail-verify: src/tools/mail_verify.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

mail-import: src/tools/mail_import.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

mail-alias-build: src/tools/mail_alias_build.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

mail-tools: $(MAIL_TOOLS)

tests/test_multipart: tests/test_multipart.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_multipart_debug: tests/test_multipart_debug.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

check-multipart: $(MP_TESTS)
	@for t in $(MP_TESTS); do $$t > /dev/null || exit 1; done

# Native TASFA dispatcher/crypto regression tests, independent of CWIST.
# Requires zlib, Zstd, Brotli and OpenSSL development packages plus pkg-config.
PKG_CONFIG ?= pkg-config
TASFA_COMPRESSION_TEST_CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
TASFA_COMPRESSION_TEST_PACKAGES = libbrotlienc libbrotlidec libzstd openssl zlib
.PHONY: check-tasfa-compression
check-tasfa-compression:
	@set -eu; \
	$(PKG_CONFIG) --exists $(TASFA_COMPRESSION_TEST_PACKAGES); \
	bin=$$(mktemp "$${TMPDIR:-/tmp}/tasfa-compression.XXXXXX"); \
	trap 'rm -f "$$bin"' EXIT HUP INT TERM; \
	$(CC) $(TASFA_COMPRESSION_TEST_CFLAGS) -DTASFA_CRYPTO_WASM_NO_CWIST \
	  $$($(PKG_CONFIG) --cflags $(TASFA_COMPRESSION_TEST_PACKAGES)) \
	  tests/test_tasfa_compression.c src/wasm_host/tasfa_crypto_wasm.c -o "$$bin" \
	  $$($(PKG_CONFIG) --libs $(TASFA_COMPRESSION_TEST_PACKAGES)); \
	"$$bin"

# Loopback adapter for the real slice-response function; not full CWIST routing.
PYTHON ?= python3
.PHONY: check-tasfa-endpoint
check-tasfa-endpoint:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -m unittest discover -s tests -p test_tasfa_benchmark.py
	@set -eu; \
	out=$$(mktemp "$${TMPDIR:-/tmp}/tasfa-endpoint.XXXXXX"); \
	trap 'rm -f "$$out"' EXIT HUP INT TERM; \
	CC="$(CC)" PKG_CONFIG="$(PKG_CONFIG)" $(PYTHON) tools/benchmark_tasfa_compression.py \
	  --verify-only --sizes 1 --output "$$out"

# Held-connection load generator for the C1M runs (run_c1m_held_bench.sh).
# Links the same BoringSSL build cwist uses.
tools/connhold: tools/connhold.c
	$(CC) -O2 -Wall -Wextra -I$(CWIST_ROOT)/lib/boringssl/include -o $@ $< \
		$(CWIST_ROOT)/lib/boringssl/build/libssl.a $(CWIST_ROOT)/lib/boringssl/build/libcrypto.a \
		-lstdc++ -pthread

tests/test_tasfa_finalize_cache: tests/test_tasfa_finalize_cache.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-tasfa-finalize
check-tasfa-finalize: tests/test_tasfa_finalize_cache
	./tests/test_tasfa_finalize_cache

tests/test_flywire_profile: tests/test_flywire_profile.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-flywire-profile
check-flywire-profile: tests/test_flywire_profile
	./tests/test_flywire_profile

tests/test_flywire_node_status: tests/test_flywire_node_status.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_flywire_nodes_render: tests/test_flywire_nodes_render.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

# The node status test writes data/flywire/: run it in a scratch directory.
.PHONY: check-flywire-status
check-flywire-status: tests/test_flywire_node_status tests/test_flywire_nodes_render
	./tests/test_flywire_nodes_render
	@d=$$(mktemp -d) && (cd "$$d" && $(CURDIR)/tests/test_flywire_node_status); rc=$$?; rm -rf "$$d"; exit $$rc

tests/test_flywire_fetch: tests/test_flywire_fetch.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

# Writes data/ and public/uploads/: run it in a scratch directory.
.PHONY: check-flywire-fetch
check-flywire-fetch: tests/test_flywire_fetch
	cd "$$(mktemp -d)" && $(CURDIR)/tests/test_flywire_fetch

tests/test_flywire_sync: tests/test_flywire_sync.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-flywire-sync
check-flywire-sync: tests/test_flywire_sync
	cd "$$(mktemp -d)" && $(CURDIR)/tests/test_flywire_sync

tests/test_post_lock: tests/test_post_lock.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_file_attachment_security: tests/test_file_attachment_security.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-file-attachment-security
check-file-attachment-security: tests/test_file_attachment_security
	./tests/test_file_attachment_security

tests/test_path_upload_security: tests/test_path_upload_security.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-path-upload-security
check-path-upload-security: tests/test_path_upload_security
	./tests/test_path_upload_security

tests/test_local_admin: tests/test_local_admin.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-local-admin
check-local-admin: tests/test_local_admin
	./tests/test_local_admin

tests/test_social: tests/test_social.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-post-lock
check-post-lock: tests/test_post_lock
	./tests/test_post_lock

tests/test_comment_format: tests/test_comment_format.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/bench_comment_submit: tests/bench_comment_submit.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-comment-format
check-comment-format: tests/test_comment_format
	./tests/test_comment_format
	node tests/test_comments_js.js

tests/test_privacy_rights: tests/test_privacy_rights.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

.PHONY: check-privacy-rights
check-privacy-rights: tests/test_privacy_rights
	./tests/test_privacy_rights

COMMUNITY_TESTS := tests/test_utils_aho_moderation tests/test_community_roles tests/test_db_moderation tests/test_db_board_delegations tests/test_nats_moderation \
                   tests/test_render_moderation tests/test_db_portability tests/test_db_sync_anti_entropy

tests/test_utils_aho_moderation: tests/test_utils_aho_moderation.c src/utils/aho_moderation.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(UTIL_LIBS)

tests/test_community_roles: tests/test_community_roles.c src/engine/community.c src/db/user.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $^ $(LDFLAGS) $(LIBS)

tests/test_db_moderation: tests/test_db_moderation.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_nats_moderation: tests/test_nats_moderation.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_db_board_delegations: tests/test_db_board_delegations.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_render_moderation: tests/test_render_moderation.c src/render/render_moderation.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

NOTIFICATION_TESTS := tests/test_config tests/test_db_notification tests/test_render_notifications

tests/test_config: tests/test_config.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_db_notification: tests/test_db_notification.c $(SERVER_OBJS) $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $< $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

tests/test_render_notifications: tests/test_render_notifications.c src/render/render_notifications.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

.PHONY: check-notifications
check-notifications: $(NOTIFICATION_TESTS)
	@for t in $(NOTIFICATION_TESTS); do $$t || exit 1; done

tests/test_db_portability: tests/test_db_portability.c src/db/db_portability.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

tests/test_db_sync_anti_entropy: tests/test_db_sync_anti_entropy.c src/db/db_sync_anti_entropy.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

.PHONY: check-sqlite-partition-poc
check-sqlite-partition-poc:
	@set -eu; \
	$(PKG_CONFIG) --exists sqlite3; \
	bin=$$(mktemp "$${TMPDIR:-/tmp}/sqlite-partition-poc.XXXXXX"); \
	trap 'rm -f "$$bin"' EXIT HUP INT TERM; \
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror \
	  $$($(PKG_CONFIG) --cflags sqlite3) tests/test_sqlite_partition_poc.c \
	  -o "$$bin" $$($(PKG_CONFIG) --libs sqlite3); \
	"$$bin"

.PHONY: check-community
check-community: $(COMMUNITY_TESTS)
	@for t in $(COMMUNITY_TESTS); do $$t || exit 1; done

UTIL_TESTS := tests/test_utils_cache tests/test_utils_reqshare tests/test_utils_swr tests/test_image_size tests/test_image_contrast tests/test_mecab_concurrency tests/test_acme_challenge
UTIL_LIBS := $(CWIST_LIB) $(CWIST_DEPS) -pthread -ldl -lm -lstdc++ -lz

tests/test_acme_challenge: tests/test_acme_challenge.c tests/stubs/acme_test_stubs.c src/utils/acme_challenge.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(UTIL_LIBS) $(CURL_LIBS) $(SSL_LIBS)

tests/test_image_size: tests/test_image_size.c src/utils/image_size.c src/utils/stb_image_impl.c
	$(CC) $(CFLAGS) -o $@ $^ -pthread -lm

tests/test_image_contrast: tests/test_image_contrast.c src/utils/image_contrast.c src/utils/stb_image_impl.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(UTIL_LIBS)

tests/test_mecab_concurrency: tests/test_mecab_concurrency.c src/db/fts5_mecab_tokenizer.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(UTIL_LIBS) $(MECAB_LIBS)

tests/test_utils_cache: tests/test_utils_cache.c tests/stubs/utils_test_stubs.c src/utils/cache.c
	$(CC) $(CFLAGS) -o $@ $^ $(UTIL_LIBS)

tests/test_utils_reqshare: tests/test_utils_reqshare.c tests/stubs/utils_test_stubs.c src/utils/reqshare.c
	$(CC) $(CFLAGS) -o $@ $^ $(UTIL_LIBS)

tests/test_utils_swr: tests/test_utils_swr.c src/utils/cache.c src/utils/reqshare.c src/engine/refresh.c tests/stubs/utils_test_stubs.c
	$(CC) $(CFLAGS) -o $@ $^ $(UTIL_LIBS)

.PHONY: check-utils
check-utils: $(UTIL_TESTS)
	@for t in $(UTIL_TESTS); do $$t || exit 1; done

tests/test_realtime: tests/test_realtime.c src/realtime/realtime.c
	$(CC) $(CFLAGS) -o $@ $^ -pthread

tests/test_realtime_nats: tests/test_realtime_nats.c tests/stubs/realtime_nats_stubs.c src/nats/fly_nats.c src/realtime/realtime.c $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ tests/test_realtime_nats.c tests/stubs/realtime_nats_stubs.c src/nats/fly_nats.c src/realtime/realtime.c $(LDFLAGS) $(LIBS)

.PHONY: check-realtime check-realtime-http check-realtime-nats
check-realtime: tests/test_realtime tests/test_config minjs
	./tests/test_realtime
	./tests/test_config
	node tests/test_realtime_js.js
	node tests/test_svg_invert_js.js
	node tests/test_tasfa_media.js
	node tests/test_tasfa_sw.js

check-realtime-http: $(TARGET)
	./tools/realtime_smoke_test.sh

check-realtime-nats: tests/test_realtime_nats
	python3 tests/test_realtime_nats.py

tests/test_audit: tests/test_audit.c src/audit/audit.c src/crypto/fly_crypto.o $(MD4C_LIB) $(LIBMAGIC_A)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

.PHONY: check-audit
check-audit: tests/test_audit
	./tests/test_audit

tests/test_utils_traffic_guard: tests/test_utils_traffic_guard.c src/utils/traffic_guard.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(CWIST_LIB) $(CWIST_DEPS) $(SSL_LIBS) -pthread -ldl -lm -lstdc++ -lz

.PHONY: check-traffic-guard
check-traffic-guard: tests/test_utils_traffic_guard
	./tests/test_utils_traffic_guard

.PHONY: check-acme-cluster
check-acme-cluster: $(TARGET)
	./tools/acme_cluster_smoke_test.sh
	./tools/cert_renewal_args_test.sh

tests/test_autoupdate: tests/test_autoupdate.c src/tools/autoupdate.c
	$(CC) -std=c17 -O2 -Wall -Wextra -Wno-unused-function -o $@ tests/test_autoupdate.c

check-autoupdate: fly-autoupdate tests/test_autoupdate
	./tests/test_autoupdate
	sh tests/test_autoupdate.sh ./fly-autoupdate

test: check-utils check-tasfa-compression check-tasfa-endpoint check-render check-multipart check-tasfa-finalize check-flywire-profile check-flywire-status check-flywire-fetch check-flywire-sync check-file-attachment-security check-path-upload-security check-local-admin check-community check-audit check-traffic-guard check-notifications check-sqlite-partition-poc check-privacy-rights check-realtime check-realtime-http check-realtime-nats check-acme-cluster check-autoupdate $(TARGET)
	./tools/smoke_test.sh

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(TARGET) $(MAIL_TOOLS) $(RENDER_TESTS) $(MP_TESTS) tests/render_file tests/test_leak_loop tests/test_tasfa_finalize_cache tests/test_flywire_profile tests/test_flywire_node_status tests/test_flywire_nodes_render tests/test_file_attachment_security tests/test_local_admin tests/test_utils_traffic_guard tests/test_privacy_rights tests/test_realtime tests/test_realtime_nats tests/test_config $(UTIL_TESTS) $(NOTIFICATION_TESTS) tools/connhold fly-autoupdate fly-autoupdate.new tests/test_autoupdate
	rm -rf build-wasm

# --- WASM: sandboxed TASFA crypto (opt-in, experimental) -------------------
# The module is a WASI preview1 binary; enabling it at runtime is done via the
# TASFA_CRYPTO_WASM environment variable, so nothing here is on the default
# build path.
WASI_SDK ?= $(HOME)/toolchains/wasi-sdk-25.0-x86_64-linux
WASMTIME ?= $(shell command -v wasmtime 2>/dev/null || echo $(HOME)/toolchains/wasmtime-v25.0.2-x86_64-linux/wasmtime)

wasm-tasfa-crypto:
	@mkdir -p build-wasm
	$(WASI_SDK)/bin/clang --target=wasm32-wasi -std=c17 -O2 -Wall -Wextra \
	    -o build-wasm/tasfa_crypto.wasm wasm/tasfa_crypto_module.c -Wl,--gc-sections

wasm-tasfa-crypto-test: wasm-tasfa-crypto
	$(CC) -O2 -Wall -o build-wasm/tasfa_crypto_ref wasm/tasfa_crypto_ref.c -lcrypto
	WASMTIME=$(WASMTIME) python3 wasm/test_parity.py
	$(CC) -O2 -Wall -I. -o build-wasm/test_wasm_host tests/test_wasm_host.c \
	    src/wasm_host/tasfa_crypto_wasm.c
	TASFA_CRYPTO_WASM=$(CURDIR)/build-wasm/tasfa_crypto.wasm \
	    TASFA_WASMTIME=$(WASMTIME) ./build-wasm/test_wasm_host

.PHONY: wasm-tasfa-crypto wasm-tasfa-crypto-test

# --- WASM: sandboxed brotli (offline precompression jobs) -------------------
# Vendored brotli 1.2 (third_party/brotli, MIT) compiled to wasm32-wasi; the
# module streams decompression so hosts never size the output buffer up
# front.  Interop with the system libbrotli used in production is enforced
# by wasm/test_brotli_diff.py in both directions.
wasm-brotli:
	@mkdir -p build-wasm/brotli-obj
	@set -eu; for f in third_party/brotli/c/common/*.c third_party/brotli/c/dec/*.c third_party/brotli/c/enc/*.c; do \
	  o=build-wasm/brotli-obj/$${f#third_party/brotli/c/}; o=$${o%.c}.o; \
	  mkdir -p $$(dirname $$o); \
	  if [ ! -f $$o ]; then \
	    $(WASI_SDK)/bin/clang --target=wasm32-wasi -std=c17 -O2 \
	      -I third_party/brotli/c/include -c $$f -o $$o; \
	  fi; \
	done
	$(WASI_SDK)/bin/clang --target=wasm32-wasi -std=c17 -O2 -Wall \
	  -I third_party/brotli/c/include -o build-wasm/brotli.wasm \
	  wasm/brotli_module.c $$(find build-wasm/brotli-obj -name '*.o') -Wl,--gc-sections

wasm-brotli-test: wasm-brotli
	$(CC) -O2 -std=c17 -Wall \
	  $$(pkg-config --cflags libbrotlienc libbrotlidec) \
	  -o build-wasm/brotli_sys_ref wasm/brotli_module.c \
	  $$(pkg-config --libs libbrotlienc libbrotlidec libbrotlicommon)
	WASMTIME=$(WASMTIME) python3 wasm/test_brotli_diff.py

.PHONY: wasm-brotli wasm-brotli-test

# --- WASM: sandboxed string utilities ---------------------------------------
# src/utils/strutil_pure.h is the single implementation behind utils.c and
# sql_escape.c; the module compiles it with plain malloc and exposes the
# framed protocol from wasm/strutil_module.c.
wasm-strutil:
	@mkdir -p build-wasm
	$(WASI_SDK)/bin/clang --target=wasm32-wasi -std=c17 -O2 -Wall -I. \
	  -o build-wasm/strutil.wasm wasm/strutil_module.c -Wl,--gc-sections

wasm-strutil-test: wasm-strutil
	WASMTIME=$(WASMTIME) python3 wasm/test_strutil_diff.py

.PHONY: wasm-strutil wasm-strutil-test

# --- WASM: client-side tag world map layout & BFS kernel --------------------
# Compiles src/utils/tag_layout_core.h + wasm-client/tagmap_module.c with
# CWIST v4's <cwist/wasm/typedarray.h> zero-copy TypedArray views.
EMCC ?= emcc

wasm-tagmap:
	@mkdir -p build-wasm
	$(EMCC) -O2 -std=c17 -Wall -I src/utils $(CWIST_INCLUDES) \
	  wasm-client/tagmap_module.c \
	  -sEXPORTED_FUNCTIONS=_fb_tagmap_init,_fb_tagmap_layout,_fb_tagmap_bfs,_fb_tagmap_hit_test,_fb_tagmap_x_ptr,_fb_tagmap_x_len,_fb_tagmap_y_ptr,_fb_tagmap_y_len,_fb_tagmap_r_ptr,_fb_tagmap_r_len,_fb_tagmap_rank_ptr,_fb_tagmap_rank_len,_fb_tagmap_hop_ptr,_fb_tagmap_hop_len,_fb_tagmap_continent_ptr,_fb_tagmap_continent_len,_fb_tagmap_cx_ptr,_fb_tagmap_cx_len,_fb_tagmap_cy_ptr,_fb_tagmap_cy_len,_fb_tagmap_cboard_ptr,_fb_tagmap_cboard_len,_malloc,_free \
	  -sEXPORTED_RUNTIME_METHODS=HEAPU8,HEAP32,HEAPF64 \
	  -sMODULARIZE -sEXPORT_NAME=createTagmapModule \
	  -o build-wasm/tagmap.js
	cp build-wasm/tagmap.js public/js/tagmap-kernel.js
	cp build-wasm/tagmap.wasm public/js/tagmap.wasm

.PHONY: wasm-tagmap

# --- WASM: client compute core (TASFA FEC/AIMD, editor & translate helpers) --
# src/utils/client_core.h + wasm-client/client_core_module.c as a standalone
# WASI reactor with zero imports, so the generated scripts can instantiate it
# synchronously.  The build re-inlines the module into editor.js,
# tasfa-download.js and post-translate.js; run `make minjs` afterwards.
wasm-client-core:
	@mkdir -p build-wasm
	$(WASI_SDK)/bin/clang --target=wasm32-wasi -mexec-model=reactor -std=c17 -O2 \
	  -Wall -Wextra -I src/utils -o build-wasm/client_core.wasm \
	  wasm-client/client_core_module.c -Wl,--gc-sections -Wl,--export-dynamic -Wl,--strip-all
	python3 tools/build_client_core_js.py

.PHONY: wasm-client-core

distclean: clean
	-$(MAKE) -C $(LIBMAGIC_DIR) distclean 2>/dev/null || true
	rm -rf third_party/md4c/build $(MD4C_LIB)
