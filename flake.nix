{
  description = "Minimal QtWebEngine browser for the Linux framebuffer / KMS";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    cursix = {
      url = "github:ChaosTheChaotic/cursix";
      inputs.cursix.follows = "nixpkgs";
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      cursix,
      ...
    }:
    let
      supportedSystems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs supportedSystems;
    in
    {
      packages = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          adblock = pkgs.callPackage ./nix/adblock.nix { };
        in
        {
          default = pkgs.callPackage ./nix/fbb.nix {
            fbbAdblock = adblock;
            cursixSrc = cursix;
          };
        }
      );

      nixosModules.default =
        { lib, ... }:
        {
          imports = [ ./nix/module.nix ];
          programs.framebuffer-browser.cursixSource = lib.mkDefault cursix;
        };

      devShells = forAllSystems (
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};

          devChooser = pkgs.runCommandLocal "fbbrowser-dev-chooser" { } ''
            mkdir -p $out
            install -m755 ${./nix/chooser-session.sh} $out/session
            install -m755 ${./nix/yield.sh} $out/yield
          '';
        in
        {
          default = pkgs.mkShell {
            nativeBuildInputs = with pkgs; [
              cmake
              pkg-config
              cargo
              rustc
              qt6.wrapQtAppsHook
              qt6.qtbase
              qt6.qtwebengine
              qt6.qtwayland
            ];

            buildInputs = [ pkgs.lxqt.qtermwidget ];

            QT_PLUGIN_PATH = "${pkgs.qt6.qtbase}/lib/qt-6/plugins";
            FBBROWSER_CHOOSER_DIR = "${devChooser}";
            FETCHCONTENT_SOURCE_DIR_CURSIX = "${cursix}";
            CPATH =
              with pkgs;
              lib.concatStringsSep ":" [
                "${qt6.qtbase}/include"
                "${qt6.qtbase}/include/QtWidgets"
                "${qt6.qtbase}/include/QtGui"
                "${qt6.qtbase}/include/QtGui/${qt6.qtbase.version}/QtGui"
                "${qt6.qtbase}/include/QtCore"
                "${qt6.qtbase}/include/QtNetwork"
                "${qt6.qtbase}/include/QtDBus"
                "${qt6.qtwebengine}/include"
                "${qt6.qtwebengine}/include/QtWebEngineCore"
                "${qt6.qtwebengine}/include/QtWebEngineWidgets"
                "${lib.getDev lxqt.qtermwidget}/include"
                "${lib.getDev lxqt.qtermwidget}/include/qtermwidget6"
              ];
          };
        }
      );
    };
}
