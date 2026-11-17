# PEANUTS(plus): the toolchain for building Peanuts Native+ (build.sh beside this file) on NixOS: JDK 21, the Android SDK (platforms;android-36, build-tools,
# CMake 3.22.1, NDK 28.2.13676358) by androidenv, Python 3.14 with lz4/capstone/fonttools, .NET 10 SDK (NativeAOT for the on-device translator; its ILCompiler
# from NuGet runs through nix-ld), SPIRV-Tools, cmake/ninja/gcc/zlib, zsh and perl's shasum for android/ondevice/build.sh.
let
  pkgs = import <nixpkgs> { config = { allowUnfree = true; android_sdk.accept_license = true; }; };
  sdk = (pkgs.androidenv.composeAndroidPackages {
    platformVersions = [ "36" ];
    buildToolsVersions = [ "35.0.0" "36.0.0" ];
    includeEmulator = false;
    includeSystemImages = false;
    includeNDK = true;
    ndkVersions = [ "28.2.13676358" ];
    includeCmake = true;
    cmakeVersions = [ "3.22.1" ];
  }).androidsdk;
  py = pkgs.python314.withPackages (p: [ p.lz4 p.capstone p.fonttools ]);
  sdkRoot = "${sdk}/libexec/android-sdk";
in pkgs.mkShell {
  packages = [ sdk pkgs.jdk21 py pkgs.dotnetCorePackages.sdk_10_0 pkgs.spirv-tools pkgs.cmake pkgs.ninja pkgs.gcc pkgs.zlib
               pkgs.zsh pkgs.perl pkgs.git pkgs.curl pkgs.zip pkgs.unzip pkgs.which pkgs.file ];
  ANDROID_HOME = sdkRoot;
  ANDROID_SDK_ROOT = sdkRoot;
  ANDROID_NDK_HOME = "${sdkRoot}/ndk/28.2.13676358";
  JAVA_HOME = "${pkgs.jdk21}";
  DOTNET_ROOT = "${pkgs.dotnetCorePackages.sdk_10_0}/share/dotnet";
  DOTNET_CLI_TELEMETRY_OPTOUT = "1";
  # The aapt2 Gradle downloads is a generic Linux binary; use the SDK's
  GRADLE_OPTS = "-Dorg.gradle.project.android.aapt2FromMavenOverride=${sdkRoot}/build-tools/36.0.0/aapt2";
}
