# sourcefish-c-scanner

C and C++ scanner for [SourceFish](https://source.fish), based on Clang's
libraries. It reads a repository's `compile_commands.json` and writes what the
indexer makes a code map of: `nodes.uim`, the definitions with their links, and
`search.uim`, the names to search for.

## Running

With [Nix](https://nixos.org/download/):

    nix run github:sourcedotfish/sourcefish-c-scanner -- --repo-path <repo> --out <repo>/.sourcefish/uim

It parses one unit per core at a time, `-j` says otherwise. `--index-system`
adds the headers outside of the repository. `--help` lists the other options.

The compiler's own headers are looked for where they were when the scanner was
built; `--resource-dir` says where they are now.

## Building

`nix build` builds it. Without Nix, it needs CMake and the libraries of Clang
18. On Ubuntu 24.04:

    apt-get install cmake ninja-build clang-18 lld-18 libclang-18-dev llvm-18-dev \
        zlib1g-dev libzstd-dev libcurl4-openssl-dev libedit-dev libxml2-dev
    cmake -G Ninja -S . -B build \
        -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 \
        -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld-18
    cmake --build build

Clang is linked in. `-DSTATIC_CLANG=OFF` uses its shared libraries instead.

On a Mac use Apple's compiler and the libraries of Nix:

    llvm() { nix build --no-link --print-out-paths --inputs-from . "nixpkgs#llvmPackages_18.$1"; }
    cmake -S . -B build -DSTATIC_CLANG=OFF \
        -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
        -DCMAKE_PREFIX_PATH="$(llvm llvm.dev);$(llvm libclang.dev)" \
        -DCLANG_RESOURCE_DIR="$(llvm libclang.lib)/lib/clang/18"
    cmake --build build
