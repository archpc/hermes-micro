DKP_IMAGE := docker.io/devkitpro/devkitppc@sha256:04bab308c032848c1ca5a09c02b4aaa4d505efd7996aab05b9a4eb15231b2868
DOLPHIN   := /Applications/Dolphin.app/Contents/MacOS/Dolphin
WORK_DIR  := $(CURDIR)
MBEDTLS_VER := 3.6.8
MBEDTLS_URL := https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$(MBEDTLS_VER)/mbedtls-$(MBEDTLS_VER).tar.bz2
MBEDTLS_SHA := bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b

CORE_SRCS := \
	src/hm_json.c \
	src/hm_sse.c \
	src/hm_approval.c \
	src/hm_acct.c \
	src/hm_store.c \
	src/hm_delegate.c \
	src/hm_runtime.c

P1A_SRCS := \
	src/hm_http_tls.c \
	src/hm_store_file.c \
	tests/phase1a_suite.c

MBEDTLS_SRCS := $(wildcard third_party/mbedtls/library/*.c)

TEST_SRCS := tests/test_suite.c

HOST_CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Itests
MBEDTLS_INC := -Iinclude -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library -DMBEDTLS_CONFIG_FILE=\"hm_mbedtls_config.h\"

.PHONY: host-build host-test wii-build wii-dolphin p1a-certs p1a-host-build p1a-wii-build clean

host-build: build/hm_test_host

build/hm_test_host: $(CORE_SRCS) $(TEST_SRCS) tests/main_host.c
	@mkdir -p build
	cc $(HOST_CFLAGS) -o $@ $(CORE_SRCS) $(TEST_SRCS) tests/main_host.c

host-test: host-build
	./build/hm_test_host
	size build/hm_test_host

wii-build:
	@mkdir -p build
	container run --rm --name hermes-micro-dkp-build \
	  -v $(WORK_DIR):/work -w /work \
	  $(DKP_IMAGE) \
	  bash -lc 'export PATH=/opt/devkitpro/devkitPPC/bin:$$PATH && \
	    powerpc-eabi-gcc -std=c11 -O2 -Wall -Wextra -Werror -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float \
	    -Iinclude -Itests -I/opt/devkitpro/libogc/include \
	    -L/opt/devkitpro/libogc/lib/wii \
	    -o build/hm_test_wii.elf $(CORE_SRCS) $(TEST_SRCS) tests/main_wii.c -lfat -logc -lm && \
	    elf2dol build/hm_test_wii.elf build/hm_test_wii.dol && \
	    powerpc-eabi-size build/hm_test_wii.elf'

wii-dolphin: wii-build
	@mkdir -p dolphin-user
	$(DOLPHIN) --batch --user $(WORK_DIR)/dolphin-user \
	  -C Dolphin.Core.GFXBackend=Null \
	  -C Dolphin.DSP.Backend=NoAudio \
	  -C Dolphin.Core.WiiSDCard=True \
	  -C Logger.Options.WriteToFile=True \
	  -C Logger.Options.Verbosity=4 \
	  -C Logger.Logs.BOOT=True \
	  -C Logger.Logs.IOS_STM=True \
	  -e $(WORK_DIR)/build/hm_test_wii.dol

p1a-certs:
	python3 tests/local_https_server.py --gen-only

fetch-mbedtls:
	@if [ ! -d third_party/mbedtls/library ]; then \
	  mkdir -p build third_party && \
	  curl -sL -o build/mbedtls-$(MBEDTLS_VER).tar.bz2 $(MBEDTLS_URL) && \
	  echo "$(MBEDTLS_SHA)  build/mbedtls-$(MBEDTLS_VER).tar.bz2" | shasum -a 256 -c - && \
	  tar -xjf build/mbedtls-$(MBEDTLS_VER).tar.bz2 -C third_party \
	    mbedtls-$(MBEDTLS_VER)/include mbedtls-$(MBEDTLS_VER)/library && \
	  mv third_party/mbedtls-$(MBEDTLS_VER) third_party/mbedtls; \
	fi

build/libmbedtls_host.a: fetch-mbedtls include/hm_mbedtls_config.h
	@mkdir -p build/mbedtls_host
	@for f in $(MBEDTLS_SRCS); do \
	  cc -std=c11 -O2 $(MBEDTLS_INC) -c $$f -o build/mbedtls_host/$$(basename $$f .c).o || exit 1; \
	done
	ar rcs $@ build/mbedtls_host/*.o

p1a-host-build: p1a-certs build/libmbedtls_host.a
	cc $(HOST_CFLAGS) $(MBEDTLS_INC) -Ibuild/certs \
	  -o build/hm_p1a_host $(CORE_SRCS) $(P1A_SRCS) tests/main_p1a_host.c build/libmbedtls_host.a
	size build/hm_p1a_host

p1a-wii-build: p1a-certs
	@mkdir -p build/mbedtls_wii
	container run --rm --name hermes-micro-dkp-p1a \
	  -v $(WORK_DIR):/work -w /work \
	  $(DKP_IMAGE) \
	  bash -lc 'export PATH=/opt/devkitpro/devkitPPC/bin:$$PATH && \
	    if [ ! -f build/libmbedtls_wii.a ]; then \
	      for f in third_party/mbedtls/library/*.c; do \
	        powerpc-eabi-gcc -std=c11 -O2 -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float \
	          -Iinclude -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library \
	          -DMBEDTLS_CONFIG_FILE=\"hm_mbedtls_config.h\" \
	          -c $$f -o build/mbedtls_wii/$$(basename $$f .c).o || exit 1; \
	      done && \
	      powerpc-eabi-ar rcs build/libmbedtls_wii.a build/mbedtls_wii/*.o; \
	    fi && \
	    powerpc-eabi-gcc -std=c11 -O2 -Wall -Wextra -Werror -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float \
	      -Iinclude -Itests -Ibuild/certs -Ithird_party/mbedtls/include -I/opt/devkitpro/libogc/include \
	      -DMBEDTLS_CONFIG_FILE=\"hm_mbedtls_config.h\" \
	      -L/opt/devkitpro/libogc/lib/wii \
	      -o build/hm_p1a_wii.elf $(CORE_SRCS) $(P1A_SRCS) tests/main_p1a_wii.c \
	      build/libmbedtls_wii.a -lfat -logc -lm && \
	    elf2dol build/hm_p1a_wii.elf build/hm_p1a_wii.dol && \
	    powerpc-eabi-size build/hm_p1a_wii.elf'

clean:
	rm -rf build
