# Builds the PSP app. Output files only (no image to run):
#   docker build -f psp-client/Dockerfile --target out -o psp-client/dist psp-client
FROM pspdev/pspdev:latest AS build
WORKDIR /src
COPY . .
RUN make

FROM scratch AS out
COPY --from=build /src/EBOOT.PBP /src/pspdl_usb.prx /src/config.example.txt /
