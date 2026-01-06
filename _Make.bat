@echo off

set CYGWIN=C:\cygwin64\bin

if not exist %CYGWIN%\bash.exe set CYGWIN=C:\msys\1.0\bin

set CHERE_INVOKING=1
@REM %CYGWIN%\bash --login -i -c 'make'
%CYGWIN%\bash --login -i -c 'make; rm ratchetron_server.prx; rm ratchetron_server.sym'