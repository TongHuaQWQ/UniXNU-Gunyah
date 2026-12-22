CC       ?= clang
CFLAGS   ?= -O2 -Wall -Wextra -Werror
SANFLAGS := -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined
BUILD    := build

.PHONY: all macos test clean install

all: macos

$(BUILD):
	@mkdir -p $(BUILD)

# Native macOS build (run directly on UniXNU macOS arm64/arm64e)
macos: $(BUILD)
	$(CC) $(CFLAGS) -dynamiclib -fPIC -pthread \
		-install_name /usr/local/lib/libGunyahHV.dylib \
		-framework IOKit -framework CoreFoundation \
		hv-compat/GunyahHV.c -o $(BUILD)/libGunyahHV.dylib
	$(CC) $(CFLAGS) -pthread -Ihv-compat \
		hv-compat/hv_selftest.c -L$(BUILD) -lGunyahHV \
		-Wl,-rpath,@executable_path -Wl,-rpath,/usr/local/lib \
		-o $(BUILD)/hv_selftest
	$(CC) $(CFLAGS) -pthread -framework IOKit -framework CoreFoundation \
		vmm/uke-vmm.c -o $(BUILD)/uke-vmm
	$(CC) $(CFLAGS) -fobjc-arc -dynamiclib -fPIC -pthread \
		-install_name /usr/local/lib/libGunyahVZ.dylib \
		-framework Foundation -framework IOKit -framework CoreFoundation \
		vz-compat/GunyahVZ.m -o $(BUILD)/libGunyahVZ.dylib
	$(CC) $(CFLAGS) -fobjc-arc -pthread -Ivz-compat \
		-framework Foundation \
		vz-compat/vz_selftest.m -L$(BUILD) -lGunyahVZ \
		-Wl,-rpath,@executable_path -Wl,-rpath,/usr/local/lib \
		-o $(BUILD)/vz_selftest
	$(CC) $(CFLAGS) -fobjc-arc -pthread -Ivz-compat \
		-framework Foundation \
		vz-compat/gunyah-vfkit.m -L$(BUILD) -lGunyahVZ \
		-Wl,-rpath,@executable_path -Wl,-rpath,/usr/local/lib \
		-o $(BUILD)/gunyah-vfkit
	$(CC) $(CFLAGS) -fobjc-arc -pthread -Ivz-compat \
		-framework AppKit -framework QuartzCore -framework CoreGraphics -framework Foundation \
		vz-compat/gunyah-gui.m -L$(BUILD) -lGunyahVZ \
		-Wl,-rpath,@executable_path -Wl,-rpath,/usr/local/lib \
		-o $(BUILD)/gunyah-gui
	$(CC) $(CFLAGS) -pthread -Ivk-passthrough \
		vk-passthrough/gunyah-vkd.c -o $(BUILD)/gunyah-vkd
	@if command -v codesign >/dev/null 2>&1; then \
		codesign -s - -f $(BUILD)/libGunyahHV.dylib $(BUILD)/hv_selftest $(BUILD)/uke-vmm $(BUILD)/libGunyahVZ.dylib $(BUILD)/vz_selftest $(BUILD)/gunyah-vfkit $(BUILD)/gunyah-gui $(BUILD)/gunyah-vkd 2>/dev/null || true; \
	fi
	@ls -lh $(BUILD)/libGunyahHV.dylib $(BUILD)/hv_selftest $(BUILD)/uke-vmm $(BUILD)/libGunyahVZ.dylib $(BUILD)/vz_selftest $(BUILD)/gunyah-vfkit $(BUILD)/gunyah-gui $(BUILD)/gunyah-vkd

install: macos
	install -d /usr/local/bin /usr/local/lib /usr/local/include
	install -m 0755 $(BUILD)/libGunyahHV.dylib /usr/local/lib/libGunyahHV.dylib
	install -m 0644 hv-compat/GunyahHV.h /usr/local/include/GunyahHV.h
	install -m 0755 $(BUILD)/libGunyahVZ.dylib /usr/local/lib/libGunyahVZ.dylib
	install -m 0644 vz-compat/GunyahVZ.h /usr/local/include/GunyahVZ.h
	install -m 0755 $(BUILD)/uke-vmm /usr/local/bin/uke-vmm
	install -m 0755 $(BUILD)/gunyah-vfkit /usr/local/bin/gunyah-vfkit
	install -m 0755 $(BUILD)/gunyah-gui /usr/local/bin/gunyah-gui
	install -m 0755 $(BUILD)/gunyah-vkd /usr/local/bin/gunyah-vkd
	install -m 0755 vmm/uke-linux /usr/local/bin/uke-linux
	install -m 0755 vmm/uke-docker /usr/local/bin/uke-docker
	@if [ ! -e /usr/local/bin/docker ] || [ -L /usr/local/bin/docker ]; then ln -sf /usr/local/bin/uke-docker /usr/local/bin/docker; fi

# Host ASan/UBSan unit tests (Linux CI & macOS)
test: $(BUILD)
	$(CC) $(SANFLAGS) -Ivmm tests/test_virtio_blk.c -o $(BUILD)/test_virtio_blk
	$(BUILD)/test_virtio_blk
	$(CC) $(SANFLAGS) -Ivmm tests/test_virtio_net.c -o $(BUILD)/test_virtio_net
	$(BUILD)/test_virtio_net
	$(CC) $(SANFLAGS) -Ivmm tests/test_virtio_9p.c -o $(BUILD)/test_virtio_9p
	$(BUILD)/test_virtio_9p
	$(CC) $(SANFLAGS) -Ivmm tests/test_virtio_vsock.c -o $(BUILD)/test_virtio_vsock
	$(BUILD)/test_virtio_vsock
	$(CC) $(SANFLAGS) -Ivmm tests/test_virtio_gpu.c -o $(BUILD)/test_virtio_gpu
	$(BUILD)/test_virtio_gpu
	$(CC) $(SANFLAGS) -DGUNYAH_HV_MOCK_BACKEND=1 -Ihv-compat \
		hv-compat/GunyahHV.c tests/test_hv_compat.c -o $(BUILD)/test_hv_compat
	$(BUILD)/test_hv_compat

clean:
	rm -rf $(BUILD)
