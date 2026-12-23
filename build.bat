@echo off
chcp 65001

set STATIC_FLAGS=
set JPEG_LINK=-lturbojpeg

if "%1"=="release" (
    set STATIC_FLAGS=-static -static-libgcc -static-libstdc++
    set JPEG_LINK=-lturbojpeg
    echo [RELEASE] Lien ket tinh runtime C/C++, winpthread va libturbojpeg ^(chi dung DLL he thong Windows^)...
)

echo Dang bien dich tai nguyen icon...
windres -I Shared Shared\app.rc -O coff -o app_res.o
if errorlevel 1 exit /b 1

echo Dang bien dich Manager...
g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 Manager\Core\*.cpp Manager\FileTransfer\*.cpp Manager\Media\*.cpp Manager\UI\*.cpp Shared\*.cpp app_res.o -o Manager.exe -O2 %STATIC_FLAGS% -luser32 -lgdi32 -lws2_32 -lpsapi -lole32 -lgdiplus %JPEG_LINK% -lwinmm -lcomctl32 -liphlpapi -lshell32 -lcomdlg32 -lbcrypt -mwindows -DUNICODE -D_UNICODE
if errorlevel 1 (
    if exist app_res.o del /q app_res.o
    exit /b 1
)

echo Dang bien dich Client...
g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 Client\Core\*.cpp Client\FileTransfer\*.cpp Client\Media\*.cpp Client\System\*.cpp Shared\*.cpp app_res.o -o Client.exe -O2 %STATIC_FLAGS% -luser32 -lgdi32 -lgdiplus -lole32 -lpsapi -lws2_32 %JPEG_LINK% -lwinmm -lcomctl32 -liphlpapi -ld3d11 -ldxgi -lbcrypt -mwindows -DUNICODE -D_UNICODE
if errorlevel 1 (
    if exist app_res.o del /q app_res.o
    exit /b 1
)

if exist app_res.o del /q app_res.o
echo Hoan tat!

if "%1"=="test" (
    echo.
    echo Dang bien dich bo kiem thu M3...
    g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 tests\test_file_transfer.cpp Manager\FileTransfer\FileManager.cpp Client\FileTransfer\FileWorker.cpp Shared\CRC32.cpp Shared\Utils.cpp Shared\PathSanitizer.cpp -o tests\test_file_transfer.exe -O2 -luser32 -lgdi32 -DUNICODE -D_UNICODE
    if errorlevel 1 (
        echo [ERROR] Bien dich test_file_transfer that bai!
        exit /b 1
    )

    echo Dang bien dich bo kiem thu M4...
    g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 tests\test_remote_features.cpp Client\System\InputInjector.cpp Client\Media\ScreenCapture.cpp Client\Core\Diagnostics.cpp Shared\CRC32.cpp Shared\Utils.cpp -o tests\test_remote_features.exe -O2 -luser32 -lgdi32 -ld3d11 -ldxgi -lturbojpeg -DUNICODE -D_UNICODE
    if errorlevel 1 (
        echo [ERROR] Bien dich test_remote_features that bai!
        exit /b 1
    )

    echo Dang bien dich bo kiem thu Auth Handshake V2...
    g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 tests\test_auth_handshake.cpp Shared\Network.cpp Shared\Crypto.cpp -o tests\test_auth_handshake.exe -O2 -lws2_32 -lbcrypt -DUNICODE -D_UNICODE
    if errorlevel 1 (
        echo [ERROR] Bien dich test_auth_handshake that bai!
        exit /b 1
    )

    echo Dang bien dich bo kiem thu Crypto Security...
    g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 tests\test_crypto_security.cpp Shared\Crypto.cpp -o tests\test_crypto_security.exe -O2 -lbcrypt -DUNICODE -D_UNICODE
    if errorlevel 1 (
        echo [ERROR] Bien dich test_crypto_security that bai!
        exit /b 1
    )

    echo Dang bien dich bo kiem thu Security Hardening...
    g++ -std=c++17 -finput-charset=UTF-8 -fexec-charset=UTF-8 tests\test_security_hardening.cpp Client\Core\SessionManager.cpp Client\Core\RfbServerSession.cpp Client\Core\TrayIcon.cpp Client\Core\StatusOverlay.cpp Client\Core\DiscoveryResponder.cpp Client\Core\ClientChatWindow.cpp Client\Core\Diagnostics.cpp Client\Media\ScreenCapture.cpp Client\Media\AudioCapture.cpp Client\System\InputInjector.cpp Client\System\SysMonitor.cpp Client\FileTransfer\FileWorker.cpp Shared\*.cpp -o tests\test_security_hardening.exe -O2 -luser32 -lgdi32 -lgdiplus -lole32 -lpsapi -lws2_32 -lturbojpeg -lwinmm -lcomctl32 -liphlpapi -ld3d11 -ldxgi -lbcrypt -lshell32 -DUNICODE -D_UNICODE
    if errorlevel 1 (
        echo [ERROR] Bien dich test_security_hardening that bai!
        exit /b 1
    )

    echo.
    echo ========================================
    echo CHAY KIEM THU TEST_FILE_TRANSFER
    echo ========================================
    tests\test_file_transfer.exe
    if errorlevel 1 (
        echo [ERROR] test_file_transfer that bai!
        exit /b 1
    )

    echo.
    echo ========================================
    echo CHAY KIEM THU TEST_REMOTE_FEATURES
    echo ========================================
    tests\test_remote_features.exe
    if errorlevel 1 (
        echo [ERROR] test_remote_features that bai!
        exit /b 1
    )

    echo.
    echo ========================================
    echo CHAY KIEM THU TEST_AUTH_HANDSHAKE
    echo ========================================
    tests\test_auth_handshake.exe
    if errorlevel 1 (
        echo [ERROR] test_auth_handshake that bai!
        exit /b 1
    )

    echo.
    echo ========================================
    echo CHAY KIEM THU TEST_CRYPTO_SECURITY
    echo ========================================
    tests\test_crypto_security.exe
    if errorlevel 1 (
        echo [ERROR] test_crypto_security that bai!
        exit /b 1
    )

    echo.
    echo ========================================
    echo CHAY KIEM THU TEST_SECURITY_HARDENING
    echo ========================================
    tests\test_security_hardening.exe
    if errorlevel 1 (
        echo [ERROR] test_security_hardening that bai!
        exit /b 1
    )

    echo.
    echo [SUCCESS] Toan bo bo kiem thu da chay va vuot qua!
    exit /b 0
)
