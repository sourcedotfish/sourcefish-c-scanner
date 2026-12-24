{ lib, stdenv, cmake, ninja, llvmPackages_18 }:

stdenv.mkDerivation {
  pname = "sourcefish-c-scanner";
  version = "0-unstable";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [ ./CMakeLists.txt ./src ];
  };

  nativeBuildInputs = [ cmake ninja ];
  buildInputs = [ llvmPackages_18.llvm llvmPackages_18.libclang ];

  cmakeFlags = [
    (lib.cmakeBool "STATIC_CLANG" false)
    (lib.cmakeFeature "CLANG_RESOURCE_DIR" "${lib.getLib llvmPackages_18.libclang}/lib/clang/18")
  ];

  meta = {
    description = "C and C++ scanner for SourceFish";
    homepage = "https://github.com/sourcedotfish/sourcefish-c-scanner";
    license = lib.licenses.mit;
    mainProgram = "sourcefish-c-scanner";
    platforms = lib.platforms.unix;
  };
}
