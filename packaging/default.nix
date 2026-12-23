# 发行包：Linux 与 Windows x64 的本机库、NuGet 包。第三方源码按 cmake/dependencies.json 固定并静态链接。
{ pkgs, version, source, referencePython }:
let
  inherit (pkgs) lib;
  dependencies = lib.importJSON ../cmake/dependencies.json;
  pinned = lib.mapAttrs (_: d: pkgs.fetchurl { inherit (d) url sha256; }) dependencies;
  archives = pkgs.linkFarm "uss-dependencies" (lib.mapAttrs' (name: src: lib.nameValuePair "${name}-${dependencies.${name}.version}.tar.gz" src) pinned);
  bundled = [ "-DUSS_BUNDLED_DEPS=ON" "-DUSS_DEPS_DIR=${archives}" "-DCMAKE_BUILD_TYPE=RelWithDebInfo" "-DCMAKE_INSTALL_LIBDIR=lib" ];

  # 随包附带的许可证：静态链接进来的第三方库，以及编译器的运行库。from 是源码包时取其中的 file。
  notices = runtime: pkgs.runCommand "uss-third-party-notices" { } ''
    {
      echo "本软件静态链接了下列组件，它们按各自的许可证授权。"
      ${lib.concatMapStrings ({ title, from, file }: ''
        printf '\n%s\n%s\n%s\n\n' "$(printf '%.0s=' {1..78})" "${title}" "$(printf '%.0s=' {1..78})"
        if [ -d ${from} ]; then cat ${from}/${file}; else tar xOf ${from} --wildcards --no-wildcards-match-slash '*/${file}'; fi
      '') ([
        { title = "LZ4"; from = pinned.lz4; file = "lib/LICENSE"; }
        { title = "Zstandard"; from = pinned.zstd; file = "LICENSE"; }
        { title = "xxHash"; from = pinned.xxhash; file = "LICENSE"; }
        { title = "yyjson"; from = pinned.yyjson; file = "LICENSE"; }
      ] ++ runtime)}
    } > $out
  '';

  # 去掉调试信息另存一份，现场的崩溃转储才有办法分析。
  splitSymbols = { objcopy, files }: lib.concatMapStrings (f: ''
    mkdir -p $symbols
    ${objcopy} --only-keep-debug $out/${f} $symbols/${baseNameOf f}.debug
    ${objcopy} --strip-unneeded --add-gnu-debuglink=$symbols/${baseNameOf f}.debug $out/${f}
  '') files;

  # Zig 自带各版本 glibc 的链接信息和静态的 libc++。2.27 与 .NET 10 要求的最低版本相同。
  zig = command: pkgs.writeShellScript "zig-${command}" ''exec ${pkgs.zig}/bin/zig ${command} -target x86_64-linux-gnu.2.27 "$@"'';

  linux = pkgs.stdenvNoCC.mkDerivation {
    pname = "uss-linux-x64";
    inherit version;
    src = source;
    outputs = [ "out" "symbols" ];
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja pkgs.binutils pkgs.patchelf referencePython ];
    cmakeFlags = bundled ++ [ "-DCMAKE_C_COMPILER=${zig "cc"}" "-DCMAKE_CXX_COMPILER=${zig "c++"}" "-DUSS_REFERENCE_TESTS=ON" ];
    preConfigure = "export ZIG_GLOBAL_CACHE_DIR=$TMPDIR/zig";
    # 沙箱里没有标准位置的装载器，所以装好之后把构建目录里的程序改成用 Nix 的，再运行测试；测的是同一份库。
    doInstallCheck = true;
    installCheckPhase = ''
      cp $out/lib/libuss.so.${version} libuss.so.${version}
      for f in uss-cli tests/uss_{core_tests,c_smoke,process_test}; do
        patchelf --set-interpreter ${pkgs.glibc}/lib/ld-linux-x86-64.so.2 --set-rpath "$PWD" $f
      done
      ctest -j $NIX_BUILD_CORES --output-on-failure
    '';
    dontFixup = true;
    postInstall = ''
      ${splitSymbols { objcopy = "objcopy"; files = [ "lib/libuss.so.${version}" "bin/uss-cli" ]; }}
      cp ${source}/LICENSE ${source}/NOTICE $out/
      cp ${notices [
        { title = "LLVM libc++, libc++abi, libunwind"; from = "${pkgs.zig}/lib/zig"; file = "libcxx/LICENSE.TXT"; }
        { title = "Zig 编译器运行库"; from = pkgs.zig.src; file = "LICENSE"; }
      ]} $out/THIRD_PARTY_NOTICES.txt

      echo "核对：只依赖 glibc 2.27 以内的符号，只导出 C 接口"
      [ "$(patchelf --print-rpath $out/bin/uss-cli)|$(patchelf --print-rpath $out/lib/libuss.so)" = '$ORIGIN/../lib|' ]
      [ "$(patchelf --print-interpreter $out/bin/uss-cli)" = /lib64/ld-linux-x86-64.so.2 ]
      for f in $out/lib/libuss.so $out/bin/uss-cli; do
        newest=$(objdump -T $f | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -1)
        [ "$(printf '%s\nGLIBC_2.27\n' "$newest" | sort -V | tail -1)" = GLIBC_2.27 ] || { echo "$f 需要 $newest"; exit 1; }
        ! readelf -d $f | grep NEEDED | grep -vE '\[(lib(c|m|pthread|dl)\.so\.[0-9]|ld-linux-x86-64\.so\.2|libuss\.so\.[0-9.]+)\]'
      done
      ! objdump -T $out/lib/libuss.so | grep ' g ' | grep -v ' uss_core_'
    '';
  };

  win = pkgs.pkgsCross.mingw-ucrt-x86_64;
  windows = win.stdenv.mkDerivation {
    pname = "uss-win-x64";
    inherit version;
    src = source;
    outputs = [ "out" "symbols" ];
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja pkgs.wineWow64Packages.minimal pkgs.util-linux pkgs.llvmPackages.llvm ];
    cmakeFlags = bundled ++ [ "-DUSS_REFERENCE_TESTS=OFF" ];
    # Wine 不执行作业对象的内存上限，由外层的 prlimit 代替；测试程序启动时会验证它确实生效。
    preConfigure = ''
      export WINEPREFIX=$TMPDIR/wine WINEDEBUG=-all HOME=$TMPDIR LC_ALL=C.UTF-8
      cmakeFlagsArray+=("-DCMAKE_CROSSCOMPILING_EMULATOR=$(command -v prlimit);--as=2147483648;$(command -v wine)")
    '';
    postBuild = ''
      wineboot --init
      ctest -j $NIX_BUILD_CORES --output-on-failure
      wineserver -k
    '';
    dontFixup = true;
    # GNU 链接器生成的导入库 MSVC 不一定认，换成 LLVM 按同一份导出表生成的短格式导入库，两边都能用。
    postInstall = ''
      ${splitSymbols { objcopy = "${win.stdenv.cc.targetPrefix}objcopy"; files = [ "bin/uss.dll" "bin/uss-cli.exe" ]; }}
      { echo "LIBRARY uss.dll"; echo EXPORTS; llvm-readobj --coff-exports $out/bin/uss.dll | sed -n 's/^ *Name: \(uss_core_.*\)/  \1/p'; } > uss.def
      [ "$(grep -c uss_core_ uss.def)" = "$(grep -cE '^USS_API ' $out/include/uss_core.h)" ]
      llvm-dlltool -m i386:x86-64 -d uss.def -l $out/lib/uss.lib
      cp ${source}/LICENSE ${source}/NOTICE $out/
      cp ${notices [
        { title = "libstdc++ 与 libgcc：GPL-3.0，附带下面的运行库例外"; from = win.stdenv.cc.cc.src; file = "COPYING.RUNTIME"; }
        { title = "MinGW-w64 运行库"; from = win.windows.mingw_w64.src; file = "COPYING.MinGW-w64-runtime/COPYING.MinGW-w64-runtime.txt"; }
        { title = "mcfgthread"; from = win.windows.mcfgthreads.src; file = "LICENSE.md"; }
      ]} $out/THIRD_PARTY_NOTICES.txt
    '';
  };

  natives = pkgs.runCommand "uss-natives" { } ''
    mkdir -p $out/linux-x64 $out/win-x64
    cp ${linux}/lib/libuss.so ${linux}/THIRD_PARTY_NOTICES.txt $out/linux-x64/
    cp ${windows}/bin/uss.dll ${windows}/THIRD_PARTY_NOTICES.txt $out/win-x64/
  '';

  # 依赖变化后重新生成 nuget-deps.json：nix build .#uss-nuget.fetch-deps && ./result packaging/nuget-deps.json
  nuget = pkgs.buildDotnetModule {
    pname = "uss-nuget";
    inherit version;
    src = lib.fileset.toSource {
      root = ../.;
      fileset = lib.fileset.unions [ ../VERSION ../NOTICE ../bindings/dotnet ];
    };
    dotnet-sdk = pkgs.dotnet-sdk_10;
    projectFile = "bindings/dotnet/Uss.Core/Uss.Core.csproj";
    nugetDeps = ./nuget-deps.json;
    env.UseArtifactsOutput = "false";
    dontDotnetInstall = true;
    dontDotnetFixup = true;
    postInstall = ''
      cp -r ${natives} natives
      find natives bindings -exec touch -d @315619200 {} + # zip 不能表示 1980 年以前的时间
      dotnet pack bindings/dotnet/Uss.Core/Uss.Core.csproj -c Release -o $out -p:UssNativeDir=$PWD/natives -p:ContinuousIntegrationBuild=true
    '';
  };

  # 交付用的一组文件。时间戳与顺序固定，同一份源码总能得到相同的压缩包。
  release = pkgs.runCommand "uss-release-${version}" { nativeBuildInputs = [ pkgs.zip pkgs.unzip ]; } ''
    mkdir $out
    pack() { # 目录名 来源 调试信息
      cp -r --no-preserve=mode $2 $1
      find $1 -exec touch -hd @315532800 {} +
      [ ! -d $1/bin ] || chmod +x $1/bin/*
    }
    pack uss-${version}-linux-x64 ${linux}
    chmod +x uss-${version}-linux-x64/lib/libuss.so.${version}
    pack uss-${version}-win-x64 ${windows}
    pack uss-${version}-symbols-linux-x64 ${linux.symbols}
    pack uss-${version}-symbols-win-x64 ${windows.symbols}
    for d in uss-*linux-x64; do
      tar --sort=name --owner=0 --group=0 --numeric-owner -cf - $d | gzip -9n > $out/$d.tar.gz
    done
    for d in uss-*win-x64; do
      find $d -type f | LC_ALL=C sort | TZ=UTC zip -qX9 $out/$d.zip -@
    done
    mkdir nupkg && cd nupkg
    unzip -q ${nuget}/*.nupkg
    find . -exec touch -hd @315532800 {} +
    find . -type f | LC_ALL=C sort | TZ=UTC zip -qX9 $out/Uss.Core.${version}.nupkg -@
    cd $out && sha256sum * > SHA256SUMS
  '';
in
{
  uss-linux-x64 = linux;
  uss-win-x64 = windows;
  uss-nuget = nuget;
  uss-release = release;
}
