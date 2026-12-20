#!/bin/sh
# Build the PSP app in Docker -> psp-client/dist/ (EBOOT.PBP, pspdl_usb.prx, config.example.txt)
cd "$(dirname "$0")" && docker build -f psp-client/Dockerfile --target out -o psp-client/dist psp-client
