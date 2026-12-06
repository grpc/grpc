@rem Copyright 2016 gRPC authors.
@rem
@rem Licensed under the Apache License, Version 2.0 (the "License");
@rem you may not use this file except in compliance with the License.
@rem You may obtain a copy of the License at
@rem
@rem     http://www.apache.org/licenses/LICENSE-2.0
@rem
@rem Unless required by applicable law or agreed to in writing, software
@rem distributed under the License is distributed on an "AS IS" BASIS,
@rem WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
@rem See the License for the specific language governing permissions and
@rem limitations under the License.

@echo off
setlocal
if not defined ARTIFACTS_OUT goto :error
if not exist "%ARTIFACTS_OUT%\" (
  mkdir "%ARTIFACTS_OUT%" || goto :error
)

@rem enter repo root
cd /d %~dp0\..\..\..

@rem Use externally provided env to determine build parallelism, otherwise use default.
if "%GRPC_PROTOC_BUILD_COMPILER_JOBS%"=="" (
  set GRPC_PROTOC_BUILD_COMPILER_JOBS=2
)

set "VCVARS=%VS170COMNTOOLS%..\..\VC\Auxiliary\Build\vcvarsall.bat"
set "PLUGIN_TARGET=plugins"
call "%VCVARS%" %ARCHITECTURE% || goto :error
if /i "%ARCHITECTURE%"=="x64_arm64" (
  set "PLUGIN_TARGET=grpc_csharp_plugin"
  @rem These two targets do not run host code generators or link BoringSSL.
  call :configure cmake\build ^
    "-DCMAKE_SYSTEM_NAME=Windows" "-DCMAKE_SYSTEM_PROCESSOR=ARM64" ^
    "-DOPENSSL_NO_ASM=ON" || goto :error
) else (
  call :configure cmake\build || goto :error
)

ninja -C cmake\build -j%GRPC_PROTOC_BUILD_COMPILER_JOBS% protoc %PLUGIN_TARGET% || goto :error
xcopy /Y "cmake\build\third_party\protobuf\protoc.exe" "%ARTIFACTS_OUT%\" || goto :error
xcopy /Y "cmake\build\*_plugin.exe" "%ARTIFACTS_OUT%\" || goto :error
exit /b 0

:configure
cmake -S . -B "%~1" -G Ninja ^
  -DCMAKE_C_COMPILER="cl.exe" ^
  -DCMAKE_CXX_COMPILER="cl.exe" ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_CXX_STANDARD=17 ^
  -DgRPC_BUILD_TESTS=OFF ^
  -DgRPC_MSVC_STATIC_RUNTIME=ON ^
  -Dprotobuf_MSVC_STATIC_RUNTIME=ON ^
  -DABSL_MSVC_STATIC_RUNTIME=ON ^
  %2 %3 %4
exit /b %errorlevel%

:error
exit /b 1