FQBN ?= esp32:esp32:esp32:PartitionScheme=no_ota
PORT ?= /dev/ttyUSB0
SKETCH := espix_os

.PHONY: build flash monitor install-client clean

build:
	arduino-cli compile --fqbn $(FQBN) $(SKETCH)

flash: build
	arduino-cli upload -p $(PORT) --fqbn $(FQBN) $(SKETCH)

monitor:
	./client/espssh --serial $(PORT)

install-client:
	chmod +x client/espssh
	mkdir -p $(HOME)/bin
	ln -sf $(CURDIR)/client/espssh $(HOME)/bin/espssh
	@echo "Installed espssh -> $(HOME)/bin/espssh"

clean:
	rm -rf $(SKETCH)/build
