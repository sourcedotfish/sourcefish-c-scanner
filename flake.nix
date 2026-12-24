{
  description = "C and C++ scanner for SourceFish";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/1a164748c5d5451df848db85587cb879247d700a";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" "aarch64-darwin" ];
    in {
      packages = nixpkgs.lib.genAttrs systems (system: {
        default = nixpkgs.legacyPackages.${system}.callPackage ./package.nix { };
      });
    };
}
