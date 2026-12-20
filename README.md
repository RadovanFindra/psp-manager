# PSP Game Manager
PSP Game Manager is a project that can be used for download and manage PSP games and savedata.


## Talk to start
PSP turns 20 years old this year so decided to make this simple tool for less pain to manage games, savedata (and much more in next updates).
Tools like this can be found on Homebrew but problem is that they rely on PSP internal Wi-fi capabilities that is bit out of date.
When you want to use Wi-fi you need special access point for it that support older standard that is less secure and much slower, we talking speeds about 500Kbps This means that you need around 1-2 hours to download 1-1.5 Gb of data. 
Also many people either replaced they UMD drive or simply don't have funcianal one. So playing games from SD card needed.

This is where this tool comes to help. 
In future updates you can use your own database of games. For now use Zeus list. 
savedata you have to build yourself like  this: move save folders in "SAVADATA"


## Description
this in simple term is fancy downloader that have database of games and it's location. You can use greatest UI man has ever made to build your database, look up games and download them. Also this tool comes with great way to manage your save files. Just copy contents of your "SAVEDATA" to "SAVEDATA" folder and refresh database. Now all your files are backed up in you PC and you can copy then by finding your save and clicking on Copy button.


## Dumping your own UMDs
The PSP app (psp-client) can also copy a disc from the UMD drive back to the server.
START menu > "Dump the UMD in the drive", then pick where it goes: to the server
(no space needed on the Memory Stick), to the card as `ms0:/ISO/<Title>_<DISCID>.iso`,
or to both at once. A dump that gets interrupted continues where it stopped, so
losing Wi-Fi or turning the PSP off costs you nothing.

To go the other way, START menu > "UMD dumps on the server" lists the dumps and copies
one back onto the PSP into `ms0:/ISO/`, ready for the CFW's ISO loader. That copy
resumes too, and green marks the dumps already on the PSP.

The dumps land in `UMD/` on the server and show up on the web page under "UMD dumpy",
where you can download them or pack them to CSO (smaller, and the CFW reads it directly):

```
python webserver.py --password SECRET --umd-dir UMD --cso off
```
`--cso keep` compresses every finished dump and keeps the ISO, `--cso replace`
compresses and removes it. Over the PSP's own Wi-Fi a full disc takes hours, so
USB mode (see psp-client/README.md) is worth it here. Dump only discs you own.

## Visuals
UI is simple Tkinter. it is not perfect but it will get job done.

## Installation
NOT READY!!!!
https://github.com/RadovanFindra/psp-manager/releases \
Download latest release and extract it and run psp-manager.exe \

READY!!!
If you want to run it from source you need to install dependencies and run psp-manager.py


### Dependecies

requests - to make request for downloading file \
sqlite3 - to build and use databaze \
csv - to read .csv files\
shutil - to remove and copy dirs \
re - to check file names of illegal characters\
send2trash - to remove temp files \
tkinter - to make UI\
subprocess - to launch scripts\
os - to communicate with PC's file system\
argparse - to add arguments to script\
threading - to prevent program from freezing when copying

###  You also need depencencies for Uncpack.py  
C++ 14+\
pycryptodomex \
cryptography \
aenum \
fastxor \
packaging \
ecdsa 
### Instalation of dependecies
use this and replace "library-name" with name of library
```
pip install library-name
```


## Usage
Open terminal in downloaded folder and use 
```
python psp-manager.py
```
in case some cases use 
```
python3 psp-manager.py
```
1. Select PSP SD card
2. Check state of Databese
3. If necesery build it 
4. type name or starting part of game name that you want to download and hit    enter or just hit enter to see all games in databese
5. Click on game you want 
6. Hit Download and wait until text next to it says Currently doing: Done!
7. Now your game is on SD card ready to play and if you want you can click on Save Game's button to lauch Save games manager
8. as you can see your Game selected in Downloader is typet in find fild. just hit Find Game and you will see every save game that is for this game. 
9. Select savegame and hit copy and your save game is also on your SD card ready to load 
10. That's all if you want to download more just download. 

## Sources & Inspiration
This idea come to my heat when i saw HomeBrew App called Free Stor \
https://github.com/GorGylka/FREESTOR?tab=readme-ov-file \
Unpacker (Unpack.py originaly PSN_get_pkg_info.py) is part of app called PSN_get_pkg_info \
https://github.com/windsurfer1122/PSN_get_pkg_info 

Also Thanks to https://www.reddit.com/r/PSP/ for information about PSP file system \
And PSP Homebrew Communnity Discord server 

## Project status
Project is for educational porpuse only!
Use it only for you PSP games you own. 
This project is in Development This is first usable version. If you need something make an issue or pull request
