#!/bin/bash

wget -nc https://elm-chan.org/fsw/ff/arc/ff16.zip
unzip -n ff16.zip -d third-party/FatFs
rm third-party/FatFs/source/ffconf.h
rm third-party/FatFs/source/diskio.h
rm third-party/FatFs/source/diskio.c

wget -nc ftp://ftp.mars.org:21/pub/mpeg/libmad-0.15.1b.tar.gz
tar -xzf libmad-0.15.1b.tar.gz
mv libmad-0.15.1b third-party/libmad
