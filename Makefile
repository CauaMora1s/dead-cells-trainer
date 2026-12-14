# Build requirements: Go >= 1.22 and a 32-bit MinGW gcc (i686-w64-mingw32-gcc).
# Linux/macOS: `make`. Windows: run from an MSYS2 MINGW32 shell, or see README.

DLL_CC  ?= i686-w64-mingw32-gcc
CFLAGS  ?= -O2 -s -Wall -Wno-misleading-indentation -Wno-stringop-truncation
OUT     := dist/DeadCellsTrainer.exe

.PHONY: all clean
all: $(OUT)

app/dctrainer.dll: dll/dctrainer.c
	$(DLL_CC) $(CFLAGS) -shared -static-libgcc -mstackrealign -o $@ $<

$(OUT): app/dctrainer.dll $(wildcard app/*.go) app/ui.html
	@mkdir -p dist
	cd app && GOOS=windows GOARCH=386 CGO_ENABLED=0 go build -trimpath -ldflags "-s -w" -o ../$(OUT) .

clean:
	rm -rf dist app/dctrainer.dll
