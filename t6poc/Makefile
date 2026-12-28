# Reproducible entry points for the Trigger 6 PoC.
# Python 3 only needs pyusb + Pillow; everything else is stdlib.

VENV      ?= .venv
PY        := $(VENV)/bin/python
PIP       := $(VENV)/bin/pip
CAPTURE   ?= jua365.pcapng

.PHONY: setup dry-run verify replay help clean

help:
	@echo "make setup     create $(VENV) and install pyusb + Pillow"
	@echo "make dry-run   build and print every transfer, no hardware"
	@echo "make verify    run the capture harness against $(CAPTURE)"
	@echo "make replay    send the known-good captured frame to output 1"
	@echo "make clean     remove $(VENV) and __pycache__"

setup: $(PY)
$(PY):
	python3 -m venv $(VENV)
	$(PIP) install --upgrade pip
	$(PIP) install pyusb pillow

dry-run: setup
	$(PY) t6poc.py show --dry-run --verbose

verify: setup
	@test -f "$(CAPTURE)" || { \
		echo "Missing $(CAPTURE). Fetch it with:"; \
		echo "  git clone --depth 1 https://github.com/cyrozap/mct-usb-display-adapter-re"; \
		echo "  gunzip -c mct-usb-display-adapter-re/captures/trace-JUA365-*.pcapng.gz > $(CAPTURE)"; \
		exit 1; }
	$(PY) verify_against_capture.py $(CAPTURE)

replay: setup
	$(PY) t6poc.py show --replay frame1-1920x1080.jpg -m 1920x1080@60 -o 1

clean:
	rm -rf $(VENV) __pycache__
