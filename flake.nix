{
  description = "Ultrasound Storage SDK";

  inputs.nixpkgs.url = "github:nixos/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      inherit (nixpkgs) lib;
      eachSystem = f: lib.genAttrs [ "x86_64-linux" ] (system: f nixpkgs.legacyPackages.${system});
      version = lib.trim (builtins.readFile ./VERSION);
      # 编译与测试所需的源码
      sdkSource = lib.fileset.toSource {
        root = ./.;
        fileset = lib.fileset.unions [ ./CMakeLists.txt ./VERSION ./LICENSE ./NOTICE ./cmake ./include ./src ./cli ./tests ./tools ];
      };
      sdkLibraries = pkgs: [ pkgs.lz4 pkgs.zstd pkgs.xxhash pkgs.yyjson pkgs.doctest ];
      # 独立参考实现所用的 Python
      referencePython = pkgs: pkgs.python3.withPackages (ps: [ ps.numpy ps.lz4 ps.zstandard ps.xxhash ]);
    in
    {
      packages = eachSystem (pkgs: rec {
        # 共享库、C 头文件和 uss-cli
        uss = pkgs.stdenv.mkDerivation {
          pname = "uss";
          inherit version;
          src = sdkSource;
          nativeBuildInputs = [ pkgs.cmake pkgs.ninja pkgs.pkg-config ];
          nativeCheckInputs = [ (referencePython pkgs) ];
          cmakeFlags = [ "-DUSS_REFERENCE_TESTS=ON" ];
          buildInputs = sdkLibraries pkgs;
          doCheck = true;
        };

        default = uss;
      }
      // import ./packaging {
        inherit pkgs version;
        source = sdkSource;
        referencePython = referencePython pkgs;
      });

      checks = eachSystem (pkgs: { inherit (self.packages.${pkgs.stdenv.hostPlatform.system}) uss uss-release; });

      devShells = eachSystem (pkgs: rec {
        default = pkgs.mkShell {
          name = "uss-sdk";
          packages = [ pkgs.cmake pkgs.ninja pkgs.pkg-config (referencePython pkgs) ] ++ sdkLibraries pkgs;
        };

        # 另加 .NET 10 SDK 与 Mono，用来编译和测试 .NET 绑定
        dotnet = pkgs.mkShell {
          name = "uss-sdk-dotnet";
          inputsFrom = [ default ];
          packages = [ pkgs.dotnet-sdk_10 pkgs.mono ];
          DOTNET_CLI_TELEMETRY_OPTOUT = "1";
        };

        # 模糊测试：tools/fuzz.sh
        fuzz = pkgs.mkShell {
          name = "uss-sdk-fuzz";
          inputsFrom = [ default ];
          packages = [ pkgs.clang ];
        };
      });
    };
}
