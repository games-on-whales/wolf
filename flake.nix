{
  description = "Wolf dev environment (Nix): patched GStreamer 1.28.4 (gst-wayland-display patch chain), gst-interpipe, gst-wayland-display (Rust) and the C++ toolchain. Mirrors docker/gstreamer.Dockerfile and docker/wolf.Dockerfile; keep the pins below in sync with those files.";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    rust-overlay = {
      url = "github:oxalica/rust-overlay";
      inputs.nixpkgs.follows = "nixpkgs";
    };
    # Single source of truth for the GStreamer patch chain; the rev is pinned
    # like docker/gstreamer.Dockerfile ARG GST_WAYLAND_COMMIT.
    gst-wayland-display-src = {
      url = "github:games-on-whales/gst-wayland-display/bad0b4db9c7ebb5f1bea71ddae7edd26c7691561";
      flake = false;
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      rust-overlay,
      gst-wayland-display-src,
    }:
    let
      systems = [
        "x86_64-linux"
        "aarch64-linux"
      ];
      forAllSystems = nixpkgs.lib.genAttrs systems;

      # ---- pins, mirroring the Dockerfiles --------------------------------
      gstVersion = "1.28.4"; # docker/gstreamer.Dockerfile ARG GSTREAMER_VERSION
      rustVersion = "1.96.0"; # docker/wolf.Dockerfile ARG RUST_VERSION
      gstWdRev = "bad0b4d"; # docker/wolf.Dockerfile / gstreamer.Dockerfile GST_WAYLAND_COMMIT
      gstInterpipeRev =
        "0c454917cb3cf4f2b2f2729f5f72a4dee072c7c9"; # docker/gstreamer.Dockerfile ARG GST_INTERPIPE_REV
    in
    {
      packages =
        forAllSystems
        (system:
          let
            pkgs = import nixpkgs {
              inherit system;
              overlays = [ rust-overlay.overlays.default ];
              # Scoped to this flake's nixpkgs import only; in practice only
              # the cuda devshell pulls unfree CUDA redistributables.
              config.allowUnfree = true;
            };
            lib = pkgs.lib;

            # ---- GOW patch chain -------------------------------------------
            # The patches are authored against the GStreamer *monorepo* tree
            # (paths like a/subprojects/gst-plugins-bad/...). We build the
            # standalone gst-plugins-bad release tarball, so strip that prefix;
            # upstream nixpkgs patches (p-level 1) keep working.
            gowPatches = pkgs.runCommand "gow-gst-patches" { } ''
              mkdir -p "$out"
              for p in ${gst-wayland-display-src}/patches/*.patch; do
                sed -e 's|a/subprojects/gst-plugins-bad/|a/|g' \
                    -e 's|b/subprojects/gst-plugins-bad/|b/|g' \
                    "$p" > "$out/$(basename "$p")"
              done
            '';

            # Read patch order from patches/series, like the Dockerfile does.
            gowPatchSeries =
              lib.filter (l: l != "" && !(lib.hasPrefix "#" l))
                (lib.splitString "\n" (builtins.readFile "${gst-wayland-display-src}/patches/series"));

            gowPatchesList = map (p: "${gowPatches}/${p}") gowPatchSeries;

            # ---- gst-plugins-bad 1.28.4 + GOW patches ---------------------
            # nixpkgs ships 1.28.9 with vulkan/nvcodec disabled; we rebuild the
            # pinned 1.28.4 (the version the patch chain targets) with the
            # Dockerfile's feature set.
            gst-plugins-bad =
              pkgs.gst_all_1.gst-plugins-bad.overrideAttrs
                (old: rec {
                  version = gstVersion;
                  src = pkgs.fetchurl {
                    url = "https://gstreamer.freedesktop.org/src/gst-plugins-bad/gst-plugins-bad-${version}.tar.xz";
                    hash = "sha256-MytzIPMMYPLVlBRG0DudBeN4HywlYb776IcYvXd/Dkc=";
                  };
                  patches = (old.patches or [ ]) ++ gowPatchesList;
                  mesonFlags =
                    (lib.filter (
                      f: f != "-Dvulkan=disabled" && f != "-Dnvcodec=disabled"
                    ) old.mesonFlags)
                    ++ [
                      "-Dvulkan=enabled"
                      "-Dvulkan-video=enabled"
                      "-Dqsv=enabled"
                    ]
                    ++ lib.optionals pkgs.stdenv.hostPlatform.isx86_64 [
                      # nvcodec builds against the in-tree CUDA stubs (see the
                      # gstreamer-cuda-frame-color.patch); no CUDA toolkit needed.
                      "-Dnvcodec=enabled"
                    ];
                  nativeBuildInputs = old.nativeBuildInputs ++ (with pkgs; [
                    glslang # provides glslangValidator
                    shaderc # provides glslc
                  ]);
                  buildInputs = old.buildInputs ++ (
                    with pkgs; [
                      vulkan-headers
                      vulkan-loader
                      shaderc
                      libvpl
                    ]
                  );
                  # The vulkan plugin is off in stock nixpkgs, so upstream never
                  # needed to patch this shebang; we enable vulkan, so we must.
                  postPatch = (old.postPatch or "") + ''
                    patchShebangs ext/vulkan/shaders/bin2array.py
                  '';
                  # Same hard check as docker/gstreamer.Dockerfile: without
                  # GST_VULKAN_HAVE_VIDEO_EXTENSIONS the patched Vulkan video
                  # encoders are silently compiled out.
                  postInstall =
                    (old.postInstall or "")
                    + ''
                      hdr="$(find "$dev" "$out" -name gstvkconfig.h -print -quit || true)"
                      if [ -z "$hdr" ]; then
                        echo "ERROR: gstvkconfig.h not found, cannot verify video extensions" >&2
                        exit 1
                      fi
                      grep -q 'GST_VULKAN_HAVE_VIDEO_EXTENSIONS 1' "$hdr" || {
                        echo "ERROR: Vulkan video extensions not enabled (headers >= 1.4.317 needed)" >&2
                        exit 1
                      }
                    '';
                });

            # ---- gst-interpipe (games-on-whales fork) ----------------------
            gst-interpipe = pkgs.stdenv.mkDerivation rec {
              pname = "gst-interpipe";
              version = "0.1.0-gow-${builtins.substring 0 7 gstInterpipeRev}";
              src = pkgs.fetchurl {
                name = "gst-interpipe-${gstInterpipeRev}.tar.gz"; # extension needed by unpackPhase
                url = "https://codeload.github.com/games-on-whales/gst-interpipe/tar.gz/${gstInterpipeRev}";
                hash = "sha256-q6RVGfWK9U39DOMwW7oCFdLFIwRVt9U6zAm6+HPv/Qw=";
              };
              nativeBuildInputs = with pkgs; [
                meson
                ninja
                pkg-config
              ];
              buildInputs = with pkgs; [
                glib
                (gst_all_1.gstreamer)
                (gst_all_1.gst-plugins-base)
              ];
              mesonFlags = [ "-Denable-gtk-doc=false" ];
              meta = {
                description = "GStreamer plugin for splitting/interconnecting pipelines (games-on-whales fork)";
                homepage = "https://github.com/games-on-whales/gst-interpipe";
                license = lib.licenses.lgpl21Only;
              };
            };

            # ---- Rust toolchain, pinned like docker/wolf.Dockerfile --------
            rustToolchain = pkgs.rust-bin.stable.${rustVersion}.default.override {
              extensions = [
                "rust-src"
                "rustfmt"
                "clippy"
              ];
            };

            rustPlatform = pkgs.makeRustPlatform {
              cargo = rustToolchain;
              rustc = rustToolchain;
            };

            # ---- gst-wayland-display (custom compositor + C API) ----------
            mkGstWaylandDisplay =
              { cudaSupport ? false }:
              rustPlatform.buildRustPackage
                {
                  pname = "gst-wayland-display";
                  version = "0.4.0-gow-${builtins.substring 0 7 gstWdRev}";
                  src = gst-wayland-display-src;

                  cargoLock = {
                    lockFile = "${gst-wayland-display-src}/Cargo.lock";
                    outputHashes = {
                      # games-on-whales smithay fork (git dependency); the key
                      # format is "<crate name>-<version>" (see importCargoLock).
                      "smithay-0.7.0" = "sha256-EJpM+U9q5YCcvL6cc2pPX7bf7wRqjQi4Ff7vWsqCfrA=";
                    };
                  };

                  # gbm-sys has no pkg-config support: it links "gbm" with no
                  # -L, relying on distro default paths. Point rustc at the
                  # libgbm (mesa-libgbm in nixpkgs) lib dir explicitly.
                  RUSTFLAGS = "-L native=${pkgs.libgbm}/lib";

                  nativeBuildInputs = with pkgs; [
                    cargo-c
                    pkg-config
                    rustToolchain
                    rustPlatform.bindgenHook
                  ];

                  buildInputs = with pkgs; [
                    glib
                    (gst_all_1.gstreamer)
                    (gst_all_1.gst-plugins-base)
                    gst-plugins-bad # provides gstreamer-vulkan-1.0 (needed by the gstreamer-vulkan crate)
                    wayland
                    libxkbcommon
                    libinput
                    udev
                    mesa # egl/gbm drivers, for smithay
                    libgbm
                    libdrm
                    vulkan-headers # vulkan_bridge.c: vulkan/vulkan_core.h
                    vulkan-loader
                  ];

                  # Install every [package.metadata.capi] crate in the virtual
                  # workspace, like the Dockerfile's plain `cargo cinstall`:
                  #  - gst-plugin-wayland-display -> $out/lib/gstreamer-1.0/
                  #  - c-bindings                 -> $out/lib/ + include/ + pkgconfig
                  # The `cuda` feature is a pure cfg flag: CUDA is dlopen'ed at
                  # runtime (like ash "loaded"), no toolkit needed at build time.
                  buildPhase = ''
                    runHook preBuild
                    cargo cinstall --release --lib \
                      ${lib.optionalString cudaSupport "--features cuda"} \
                      --destdir "$out" --prefix "/" --libdir "/lib"
                    runHook postBuild
                  '';

                  installPhase = ''
                    runHook preInstall
                    runHook postInstall
                  '';

                  doCheck = false; # GPU-backed tests; run them via the repo's ci/ scripts instead

                  meta = {
                    description = "Wayland compositor producing GStreamer buffers (games-on-whales)";
                    homepage = "https://github.com/games-on-whales/gst-wayland-display";
                    license = lib.licenses.mit;
                  };
                };
          in
          rec {
            inherit
              gst-plugins-bad
              gst-interpipe
              rustToolchain
              ;
            gst-wayland-display = mkGstWaylandDisplay { cudaSupport = false; };
            gst-wayland-display-cuda = mkGstWaylandDisplay { cudaSupport = true; };
            default = gst-wayland-display;
          });

      devShells =
        forAllSystems
        (system:
          let
            pkgs = import nixpkgs {
              inherit system;
              overlays = [ rust-overlay.overlays.default ];
              # Scoped to this flake's nixpkgs import only; in practice only
              # the cuda devshell pulls unfree CUDA redistributables.
              config.allowUnfree = true;
            };
            lib = pkgs.lib;
            fpkgs = self.packages.${system};

            gstPluginPaths =
              with pkgs;
              lib.concatMapStringsSep ":" (p: "${p}/lib/gstreamer-1.0") [
                fpkgs.gst-wayland-display
                fpkgs.gst-plugins-bad
                fpkgs.gst-interpipe
                gst_all_1.gst-plugins-base
                gst_all_1.gst-plugins-good
                gst_all_1.gst-plugins-ugly
              ];

            wolfShell =
              { cudaSupport ? false }:
              pkgs.mkShell {
                name = "wolf-dev" + lib.optionalString cudaSupport "-cuda";
                # wolf sessions need uinput write access; check at shell entry.
                # Vulkan video encode additionally needs the ANV driver.

                packages =
                  with pkgs;
                  [
                    # C++ toolchain (wolf.Dockerfile builder stage) + debuggers
                    gnumake
                    clang
                    gcc
                    cmake
                    ninja
                    ccache
                    gdb
                    lldb # lldb-dap: usable as Zed's CodeLLDB adapter backend
                    pkg-config
                    git
                    # Rust, for hacking on gst-wayland-display
                    fpkgs.rustToolchain
                    cargo-c
                    rust-analyzer
                    # Vulkan debugging
                    vulkan-tools
                    vulkan-headers
                    # wolf system deps (wolf.Dockerfile builder dnf list)
                    boost
                    icu
                    glib
                    wayland
                    wayland-scanner
                    wayland-protocols
                    libinput
                    libxkbcommon
                    mesa
                    # gbm.pc + libgbm: without it gbm-sys's build script finds no
                    # pkg-config file, emits a bare -lgbm, and the
                    # wayland-display-core lib test fails to link. The Dockerfile
                    # gets this from dnf mesa-libgbm-devel.
                    libgbm
                    # PCI ids database for GPU names; exported to HWDATA_PCI_IDS
                    # below because /usr/share/hwdata/pci.ids (the hardcoded
                    # default) does not exist on NixOS. The Dockerfile gets this
                    # from dnf hwdata.
                    hwdata
                    # libclang for bindgen (input-event-codes-sys); LIBCLANG_PATH
                    # is exported below. The clang wrapper binary alone does not
                    # carry the shared library bindgen dlopen()s.
                    libclang
                    libglvnd
                    libGL
                    curl
                    openssl
                    libevdev
                    pulseaudio
                    libunwind
                    systemd
                    libdrm
                    pciutils
                    # GStreamer stack: core + base/good/ugly from nixpkgs 1.28.x,
                    # gst-plugins-bad is OUR patched 1.28.4
                    (gst_all_1.gstreamer)
                    (gst_all_1.gst-plugins-base)
                    gst_all_1.gst-plugins-good
                    gst_all_1.gst-plugins-ugly
                    fpkgs.gst-plugins-bad
                    fpkgs.gst-interpipe
                    (
                      if cudaSupport then
                        fpkgs.gst-wayland-display-cuda
                      else
                        fpkgs.gst-wayland-display
                    )
                  ]
                  ++ lib.optionals cudaSupport [
                    cudaPackages.cudatoolkit # headers for local hacking; runtime stays the driver's libcuda
                  ];

                shellHook = ''
                  echo "wolf dev shell (gst-plugins-bad ${fpkgs.gst-plugins-bad.version} + gow patches, rust ${rustVersion})"

                  # --- GStreamer environment (mirrors the container ENV) ---
                  export GST_PLUGIN_PATH="${gstPluginPaths}"

                  # PCI ids database for GPU names (see hwdata in packages).
                  export HWDATA_PCI_IDS="${pkgs.hwdata}/share/hwdata/pci.ids"

                  # bindgen dlopen()s libclang; point it at the one in packages.
                  export LIBCLANG_PATH="${pkgs.libclang.lib}/lib"
                  export GST_GL_API="''${GST_GL_API:-gles2}"
                  export GST_GL_PLATFORM="''${GST_GL_PLATFORM:-egl}"
                  export GST_GL_WINDOW="''${GST_GL_WINDOW:-surfaceless}"
                  export GST_DEBUG="''${GST_DEBUG:-2}"

                  # --- Wolf runtime environment (docker/wolf.Dockerfile ENV +
                  #     the runwolf.sh template in docs). Override any of these
                  #     before entering, or inside, the shell. ---
                  export WOLF_CFG_FOLDER="''${WOLF_CFG_FOLDER:-$PWD/cfg}"
                  export WOLF_CFG_FILE="''${WOLF_CFG_FILE:-$WOLF_CFG_FOLDER/config.toml}"
                  export WOLF_PRIVATE_KEY_FILE="''${WOLF_PRIVATE_KEY_FILE:-$WOLF_CFG_FOLDER/key.pem}"
                  export WOLF_PRIVATE_CERT_FILE="''${WOLF_PRIVATE_CERT_FILE:-$WOLF_CFG_FOLDER/cert.pem}"
                  export WOLF_RENDER_NODE="''${WOLF_RENDER_NODE:-/dev/dri/renderD128}"
                  export WOLF_LOG_LEVEL="''${WOLF_LOG_LEVEL:-INFO}"
                  export WOLF_STOP_CONTAINER_ON_EXIT="''${WOLF_STOP_CONTAINER_ON_EXIT:-TRUE}"
                  export WOLF_WAYLAND_SOCKET_WAIT_TIMEOUT_MS="''${WOLF_WAYLAND_SOCKET_WAIT_TIMEOUT_MS:-5000}"
                  export WOLF_DOCKER_SOCKET="''${WOLF_DOCKER_SOCKET:-''${XDG_RUNTIME_DIR:-/run/user/1000}/podman/podman.sock}"
                  # fake-udev: built by `make build` (the container image bakes
                  # it in; for a host build point at the binary in build/).
                  export WOLF_DOCKER_FAKE_UDEV_PATH="''${WOLF_DOCKER_FAKE_UDEV_PATH:-$PWD/build/src/fake-udev/fake-udev}"
                  export HOST_APPS_STATE_FOLDER="''${HOST_APPS_STATE_FOLDER:-$WOLF_CFG_FOLDER}"
                  export RUST_BACKTRACE="''${RUST_BACKTRACE:-full}"
                  export RUST_LOG="''${RUST_LOG:-WARN}"

                  mkdir -p -- "$WOLF_CFG_FOLDER"

                  echo "WOLF_CFG_FOLDER=$WOLF_CFG_FOLDER"
                  echo "WOLF_DOCKER_SOCKET=$WOLF_DOCKER_SOCKET"
                  echo ""
                  echo "Build:   make build"
                  echo "Run:     make run"
                  echo "Test:    make test DOCKER_SOCKET_PATH=$WOLF_DOCKER_SOCKET"
                  echo "Check:   gst-inspect-1.0 waylanddisplaysrc && gst-inspect-1.0 interpipesrc (vulkanh264enc only registers on GPUs exposing VK_KHR_video_encode)"
                  echo ""
                  if [ -w /dev/uinput ]; then
                    echo "uinput: writable"
                  else
                    echo "uinput: /dev/uinput is not writable by this user; virtual input will fail. Install 85-wolf.rules (or its services.udev equivalent) on the host."
                  fi
                '';
              };
          in
          {
            default = wolfShell { cudaSupport = false; };
            cuda = wolfShell { cudaSupport = true; };
          });
    };
}
