# Builds the flights sketch against the esp-synth emulator (shim + emulated board).
#   make          build/flights_emu
#   make test     headless tests
#   make run      start the bridge (board page on :8090, config page on :8091)
#   make firmware build for the real board
#   make flash    build and upload to the board, with wifi.json (copy wifi.example.json)
#                 (PORT=/dev/cu.usbmodemXXXX to choose the board)

ESP_SYNTH ?= $(HOME)/projects/esp-synth
U8G2      ?= $(HOME)/Documents/Arduino/libraries/U8g2/src
EMU       := $(ESP_SYNTH)/emulator
BUILD     := build

CPPFLAGS  := -I$(EMU)/shim -I$(EMU)/src -I$(U8G2) -I$(U8G2)/clib -DU8X8_NO_HW_SPI -DU8X8_NO_HW_I2C
CXXFLAGS  ?= -std=c++17 -O2 -g -Wall -Wextra
CFLAGS    ?= -O2 -g

OBJS      := $(BUILD)/main.o $(BUILD)/emu_hw.o $(BUILD)/host_display.o
U8G2_OBJS := $(patsubst $(U8G2)/clib/%.c,$(BUILD)/u8g2/%.o,$(wildcard $(U8G2)/clib/*.c))
HEADERS   := $(wildcard $(EMU)/src/*.h $(EMU)/shim/*.h $(EMU)/shim/*/*.h)
BIN       := $(BUILD)/flights_emu
FQBN      ?= esp32:esp32:esp32s3:CDCOnBoot=cdc,FlashMode=qio,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,PSRAM=opi
PORT      ?= $(firstword $(wildcard /dev/cu.usbmodem*))
ARDUINO15 := $(HOME)/Library/Arduino15/packages/esp32
ESPTOOL   ?= $(lastword $(wildcard $(ARDUINO15)/tools/esptool_py/*/esptool))
MKLITTLEFS ?= $(lastword $(wildcard $(ARDUINO15)/tools/mklittlefs/*/mklittlefs))
BOOT_APP0 ?= $(lastword $(wildcard $(ARDUINO15)/hardware/esp32/*/tools/partitions/boot_app0.bin))
BOARD     := $(BUILD)/board
FS_OFFSET := 0x610000
FS_SIZE   := 0x100000

.PHONY: all test run clean firmware flash
all: $(BIN)

$(BIN): $(OBJS) $(U8G2_OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ -lpthread

$(BUILD)/main.o: emulator/main.cpp firmware/flights/flights.ino $(HEADERS)
	@mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: $(EMU)/src/%.cpp $(HEADERS)
	@mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/u8g2/%.o: $(U8G2)/clib/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(U8G2)/clib -c $< -o $@

test: all
	ESP_SYNTH=$(ESP_SYNTH) python3 -m unittest discover -s tests -v

run: all
	ESP_SYNTH=$(ESP_SYNTH) python3 bridge/bridge.py --bin $(BIN)

firmware:
	arduino-cli compile --fqbn "$(FQBN)" --libraries $(ESP_SYNTH)/firmware/libraries --build-path $(BOARD) firmware/flights

# The board's file area (LittleFS, offset and size as in firmware/flights/partitions.csv).
$(BOARD)/fs.bin: wifi.json
	@mkdir -p $(BOARD)
	rm -rf $(BOARD)/fs && mkdir -m 700 $(BOARD)/fs && cp wifi.json $(BOARD)/fs/
	$(MKLITTLEFS) -c $(BOARD)/fs -b 4096 -p 256 -s $(FS_SIZE) $(BOARD)/fs.bin

wifi.json:
	@echo "Copy wifi.example.json to wifi.json and set your Wi-Fi name and password"; exit 1

# App and Wi-Fi file in one write, so the board restarts once.
flash: firmware $(BOARD)/fs.bin
	@test -n "$(PORT)" || { echo "No board found: connect it or set PORT="; exit 1; }
	$(ESPTOOL) --chip esp32s3 --port $(PORT) --baud 921600 --before default-reset --after hard-reset \
		write-flash -z --flash-mode keep --flash-freq keep --flash-size keep \
		0x0 $(BOARD)/flights.ino.bootloader.bin 0x8000 $(BOARD)/flights.ino.partitions.bin \
		0xe000 $(BOOT_APP0) 0x10000 $(BOARD)/flights.ino.bin $(FS_OFFSET) $(BOARD)/fs.bin

clean:
	rm -rf $(BUILD)
