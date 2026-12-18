# kepler_pins.sh: the two Apple full installers the Kepler set is rebuilt from, pinned by SHA-256.
# Both are Apple's own downloads from Apple's software-update servers; NullMoth ships none of their contents.
#   macOS Big Sur 11.7.10 (20G1427): the Kepler kexts, bundles and the x86_64 shared cache holding their executables.
#   macOS Monterey 12.7.4 (21H1123): the Metal 3802 compiler library (libLLVM) the Kepler shader compiler needs.
KEPLER_BIGSUR_URL=https://swcdn.apple.com/content/downloads/14/38/042-45246-A_NLFOFLCJFZ/jk992zbv98sdzz3rgc7mrccjl3l22ruk1c/InstallAssistant.pkg
KEPLER_BIGSUR_SHA=d1237adf7bccdc1a56ff16ba090af124ce90462e417157b37dfee8e8cd5a6d2d
KEPLER_BIGSUR_SIZE=12416490165
KEPLER_MONTEREY_URL=https://swcdn.apple.com/content/downloads/46/57/052-60131-A_KM2RH04C2D/9yzvba1uvpem2wuo95r459qno57qaizwf2/InstallAssistant.pkg
KEPLER_MONTEREY_SHA=a6886ad24bfe5f363d386ebabbefd9fa7eb09747f6949f917aa35351b14ee6fc
KEPLER_MONTEREY_SIZE=12408638012
