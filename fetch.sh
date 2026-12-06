#!/bin/bash

wget -nc https://elm-chan.org/fsw/ff/arc/ff16.zip
unzip -n ff16.zip -d third-party/FatFs
rm third-party/FatFs/source/ffconf.h
rm third-party/FatFs/source/diskio.h
rm third-party/FatFs/source/diskio.c
