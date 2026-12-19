# Reproducible Wii cross-build image: source-built devkitPPC r51 on Void Linux
# glibc (arm64). OCI index digest sha256:535c7a4402ac22978a136e12e6d38d751a8a6abe4dafacf73478db7a0ebcdd32
# (the local image id); platform manifest digest sha256:16e8a4c1410b066224033664317c1363c0ab23f26a2d5835929c319501477a05
# (the digest cited by the toolchain artifact README). Same image, two levels.
# The official devkitpro/devkitppc image remains the reference/rollback target:
#   docker.io/devkitpro/devkitppc@sha256:04bab308c032848c1ca5a09c02b4aaa4d505efd7996aab05b9a4eb15231b2868
WII_IMAGE ?= devkitppc-void:baseline
DKP_IMAGE := $(WII_IMAGE)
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
	src/hm_live.c \
	src/hm_seed.c \
	src/hm_runtime.c

P1A_SRCS := \
	src/hm_http_tls.c \
	src/hm_store_file.c \
	tests/phase1a_suite.c

TEST_SRCS := tests/test_suite.c tests/test_seed_suite.c tests/test_live_suite.c

HOST_CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Itests
MBEDTLS_INC := -Iinclude -Ithird_party/mbedtls/include -Ithird_party/mbedtls/library -DMBEDTLS_CONFIG_FILE=\"hm_mbedtls_config.h\"

entropy-host-build: p1a-certs build/libmbedtls_host.a
	cc $(HOST_CFLAGS) $(MBEDTLS_INC) -Ibuild/certs \
	  -o build/hm_entropy_host $(CORE_SRCS) src/hm_http_tls.c src/hm_store_file.c \
	  tests/phase1a_suite.c tests/main_entropy_host.c build/libmbedtls_host.a
	size build/hm_entropy_host

# Production entropy policy (no unsafe test opt-in): must fail closed without a
# provisioned seed. The harness provisions one, consumes it, then tests absence.
entropy-wii-build: p1a-certs
	container run --rm --network none --name hermes-micro-dkp-entropy \
	  -v $(WORK_DIR):/work -w /work \
	  $(DKP_IMAGE) \
	  bash -lc 'export PATH=/opt/devkitpro/devkitPPC/bin:$$PATH && \
	    if [ ! -f build/libmbedtls_wii.a ]; then echo "run make p1a-wii-build first"; exit 1; fi && \
	    powerpc-eabi-gcc -std=c11 -O2 -Wall -Wextra -Werror -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float \
	      -Iinclude -Itests -Ibuild/certs -Ithird_party/mbedtls/include -I/opt/devkitpro/libogc/include \
	      -DMBEDTLS_CONFIG_FILE=\"hm_mbedtls_config.h\" -Ithird_party/mbedtls/library \
	      -L/opt/devkitpro/libogc/lib/wii \
	      -o build/hm_entropy_wii.elf $(CORE_SRCS) src/hm_http_tls.c src/hm_store_file.c \
	      tests/phase1a_suite.c tests/main_entropy_wii.c build/libmbedtls_wii.a -lfat -logc -lm && \
	    elf2dol build/hm_entropy_wii.elf build/hm_entropy_wii.dol && \
	    powerpc-eabi-size build/hm_entropy_wii.elf'

entropy-dolphin: entropy-wii-build
	@mkdir -p dolphin-entropy
	$(DOLPHIN) --batch --user $(WORK_DIR)/dolphin-entropy \
	  -C Dolphin.Core.GFXBackend=Null \
	  -C Dolphin.DSP.Backend=NoAudio \
	  -C Dolphin.Core.WiiSDCard=True \
	  -C Dolphin.Core.EnableCustomRTC=True \
	  -C Dolphin.Core.CustomRTCValue=$$(date +%s) \
	  -C Logger.Options.WriteToFile=True \
	  -C Logger.Options.Verbosity=4 \
	  -C Logger.Logs.BOOT=True \
	  -C Logger.Logs.IOS_STM=True \
	  -e $(WORK_DIR)/build/hm_entropy_wii.dol

.PHONY: host-build host-test wii-build wii-dolphin p1a-certs p1a-certs-refresh p1a-host-build p1a-wii-build p1a-wii-test-build p1a-dolphin entropy-host-build entropy-wii-build entropy-dolphin clean

host-build: build/hm_test_host

build/hm_test_host: $(CORE_SRCS) $(TEST_SRCS) tests/main_host.c
	@mkdir -p build
	cc $(HOST_CFLAGS) -o $@ $(CORE_SRCS) $(TEST_SRCS) tests/main_host.c

host-test: host-build
	./build/hm_test_host
	size build/hm_test_host

wii-build:
	@mkdir -p build
	container run --rm --network none --name hermes-micro-dkp-build \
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

# Idempotent: regenerating certs invalidates every binary that embedded the
# previous CA (build/certs/test_ca_pem.h) and any running test server.
p1a-certs:
	@test -f build/certs/srv.crt || python3 tests/local_https_server.py --gen-only

p1a-certs-refresh:
	rm -rf build/certs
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
	@for f in third_party/mbedtls/library/*.c; do \
	  cc -std=c11 -O2 $(MBEDTLS_INC) -c $$f -o build/mbedtls_host/$$(basename $$f .c).o || exit 1; \
	done
	ar rcs $@ build/mbedtls_host/*.o

p1a-host-build: p1a-certs build/libmbedtls_host.a
	cc $(HOST_CFLAGS) $(MBEDTLS_INC) -Ibuild/certs \
	  -o build/hm_p1a_host $(CORE_SRCS) $(P1A_SRCS) tests/main_p1a_host.c build/libmbedtls_host.a
	size build/hm_p1a_host

p1a-wii-test-build: P1A_EXTRA_CFLAGS = -DHM_ALLOW_UNSAFE_TEST_ENTROPY
p1a-wii-test-build: P1A_OUT = hm_p1a_wii_test
p1a-wii-test-build: p1a-wii-build

P1A_OUT ?= hm_p1a_wii

p1a-wii-build: p1a-certs
	@mkdir -p build/mbedtls_wii
	container run --rm --network none --name hermes-micro-dkp-p1a \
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
	      $(P1A_EXTRA_CFLAGS) \
	      -Iinclude -Itests -Ibuild/certs -Ithird_party/mbedtls/include -I/opt/devkitpro/libogc/include \
	      -DMBEDTLS_CONFIG_FILE=\"hm_mbedtls_config.h\" \
	      -L/opt/devkitpro/libogc/lib/wii \
	      -o build/$(P1A_OUT).elf $(CORE_SRCS) $(P1A_SRCS) tests/main_p1a_wii.c \
	      build/libmbedtls_wii.a -lfat -logc -lm && \
	    elf2dol build/$(P1A_OUT).elf build/$(P1A_OUT).dol && \
	    powerpc-eabi-size build/$(P1A_OUT).elf'

# Phase 1A in Dolphin (TEST-ONLY entropy bypass binary). Run twice for the cross-boot
# recovery pass: the first boot writes the crash fixture and an SD flag, the second
# boot consumes it. EnableCustomRTC/CustomRTCValue pin the emulated RTC to UTC, because
# the cert fixtures are issued in UTC and newlib reports RTC time without a timezone.
p1a-dolphin: p1a-wii-test-build
	@mkdir -p dolphin-p1a
	$(DOLPHIN) --batch --user $(WORK_DIR)/dolphin-p1a \
	  -C Dolphin.Core.GFXBackend=Null \
	  -C Dolphin.DSP.Backend=NoAudio \
	  -C Dolphin.Core.WiiSDCard=True \
	  -C Dolphin.Core.EnableCustomRTC=True \
	  -C Dolphin.Core.CustomRTCValue=$$(date +%s) \
	  -C Logger.Options.WriteToFile=True \
	  -C Logger.Options.Verbosity=4 \
	  -C Logger.Logs.BOOT=True \
	  -C Logger.Logs.IOS_STM=True \
	  -e $(WORK_DIR)/build/hm_p1a_wii_test.dol

clean:
	rm -rf build
