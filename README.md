# Sprig Gameboy Emulator

Simple Gameboy Emulator built for the [Hack Club Sprig](https://sprig.hackclub.com/) forked from the [Pico-GB](https://github.com/YouMakeTech/Pico-GB) repository and modified to run on the sprig hardware.




> [!WARNING]
> I have overclocked the RP2040 to 250MHz so I have added this here as a warning just in case anyone needs to know.



## Currently Working:

* Screen
* Controls
* SD Card

## In Progress
* Audio

## Validation Pending
* Save-file and Game Boy Color compatibility need testing on hardware.

## Setup Instructions
1. Download the latest released UF2 file
2. Hold down `bootsel` on the sprig and plug it in while doing so
3. Drag and drop the UF2 file onto the device
4. Format an SD card to `FAT32` and put ROMs you own legally onto it in `.gb` or `.gbc` format
5. Insert SD Card into the slot on the back of the screen
6. Start the sprig

If done correctly then you should have your games listed!

## Controls

* Press `J` in the ROM selector to open the controller test screen.
* Press `START` and `SELECT` together to leave the controller test screen.
* The ROM loader reserves a 1 MiB flash slot; larger ROM files are rejected.

Native Game Boy Color support is provided by [Walnut-CGB](https://github.com/Mr-PauI/Walnut-CGB), pinned to commit `a42c186917516cc9c80515ceae1121600a071628`. It is a lightweight emulator core and some games may still be incompatible. The 1 MiB flash slot limits the size of supported ROM files.

# Build Instructions
**I DO NOT RECOMMEND BUILDING IF YOU DONT KNOW WHAT YOU ARE DOING!**
```sh
export PICO_SDK_PATH=~/pico-sdk
cd build
rm -rf *
cmake ..
make -j$(nproc)
```
