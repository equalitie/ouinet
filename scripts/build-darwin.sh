#!/bin/bash

set -e
set -x

DIR=`pwd`

SCRIPT_DIR=$(dirname -- "$(readlink -f -- "${BASH_SOURCE[@]}")")
ROOT=$(cd "${SCRIPT_DIR}"/.. && pwd)
# Possible targets: MAC_ARM64, OS64, SIMULATORARM64, COMBINED
PLATFORM=${PLATFORM:-MAC_ARM64}
WITH_I2PD=${WITH_I2PD:-ON}
WITH_I2PD_EXE=OFF
WITH_I2PD_LIB=ON
WITH_OUISYNC=${WITH_OUISYNC:-ON}

BUILD_TYPE='Debug'
while getopts r option; do
    case "$option" in
        r) BUILD_TYPE='Release';;
        *) echo "Default to debug build";;
    esac
done
shift $((OPTIND -1))

# Destination directory for Ouinet build outputs
OUTPUT_DIR=build-$(tr '[:upper:]' '[:lower:]' <<< "$PLATFORM")

IOS_TOOLCHAIN_PATH=${ROOT}/ios/toolchain/ios.toolchain.cmake

DEVELOPMENT_TEAM=5SR9R72Z83

MACOS_BUILD_ROOT=${DIR}/build-mac_arm64

BUNDLE_ID=ie.equalit.ouinet

BOOST_VERSION=1.88.0

if [ "$WITH_I2PD" == ON ]; then
    if [ "$PLATFORM" == MAC_ARM64 ]; then
        # i2pd exe is not supported on iOS
        WITH_I2PD_EXE=ON
    fi
else
    WITH_I2PD_EXE=OFF
    WITH_I2PD_LIB=OFF
fi

CMAKE_CONFIG_ARGS="-GXcode \
-DCMAKE_BUILD_TYPE=${BUILD_TYPE} \
-DCMAKE_TOOLCHAIN_FILE='$IOS_TOOLCHAIN_PATH' \
-DDEPLOYMENT_TARGET=14.0 \
-DBOOST_VERSION=${BOOST_VERSION}
-DWITH_I2PD_EXE=${WITH_I2PD_EXE}
-DWITH_I2PD_LIB=${WITH_I2PD_LIB}
-DWITH_OUISYNC=${WITH_OUISYNC}"

CMAKE_BUILD_ARGS="-target ALL_BUILD \
-hideShellScriptEnvironment \
-allowProvisioningUpdates \
-parallelizeTargets \
-quiet \
ENABLE_BITCODE=0 \
PRODUCT_BUNDLE_IDENTIFIER=${BUNDLE_ID} \
DEVELOPMENT_TEAM=${DEVELOPMENT_TEAM}"

######################################################################
MODES=
ALLOWED_MODES="clean build"
DEFAULT_MODES="clean build"

function check_mode {
    if echo "$MODES" | grep -q "\b$1\b"; then
        return 0
    fi
    return 1
}

function clean {
    rm -rf ${OUTPUT_DIR}
}

function config {
    mkdir -p ${OUTPUT_DIR}
    pushd ${OUTPUT_DIR}
    cmake ${ROOT} ${CMAKE_CONFIG_ARGS} -DPLATFORM=${PLATFORM} -DMACOS_BUILD_ROOT="$MACOS_BUILD_ROOT"
    popd
}

function build {
    pushd ${OUTPUT_DIR}
    cmake --build . --config ${BUILD_TYPE} -- ${CMAKE_BUILD_ARGS}
    popd
}

function combine {
    if [[ -d ${DIR}/build-OS64 ]]; then
        if [[ ${DIR}/build-SIMULATORARM64 ]]; then
            
            # Create frameworks for both architectures
            add_framework_headers \
                "${ROOT}/ios/ouinet/include" \
                "${DIR}/build-os64/${BUILD_TYPE}-iphoneos/ouinet.framework" 

            add_framework_headers \
                "${ROOT}/ios/ouinet/include" \
                "${DIR}/build-simulatorarm64/${BUILD_TYPE}-iphonesimulator/ouinet.framework" 
            
            # Bundle each slice's dSYM only when it exists: a Debug build whose
            # DEBUG_INFORMATION_FORMAT is plain "dwarf" produces no .dSYM, and
            # passing a missing -debug-symbols path makes xcodebuild fail.
            OUINET_OS64=${DIR}/build-os64/${BUILD_TYPE}-iphoneos/ouinet.framework
            OUINET_SIM=${DIR}/build-simulatorarm64/${BUILD_TYPE}-iphonesimulator/ouinet.framework
            OUINET_XCF_ARGS=(-framework "${OUINET_OS64}")
            [[ -d "${OUINET_OS64}.dSYM" ]] && \
                OUINET_XCF_ARGS+=(-debug-symbols "${OUINET_OS64}.dSYM")
            OUINET_XCF_ARGS+=(-framework "${OUINET_SIM}")
            [[ -d "${OUINET_SIM}.dSYM" ]] && \
                OUINET_XCF_ARGS+=(-debug-symbols "${OUINET_SIM}.dSYM")
            rm -rf ${DIR}/${OUTPUT_DIR}/ouinet.xcframework
            xcodebuild -create-xcframework \
                "${OUINET_XCF_ARGS[@]}" \
                -output ${DIR}/${OUTPUT_DIR}/ouinet.xcframework

            # ouinet.framework loads asio_utp as a shared library at runtime
            # (@rpath/asio_utp.framework/asio_utp). It is built as its own
            # framework (see CMakeLists.txt) and shipped in a companion
            # xcframework that the app must embed & sign alongside
            # ouinet.xcframework.
            # Select the real framework bundle (one that actually contains the
            # Mach-O binary), skipping Xcode's EagerLinkingTBDs stub frameworks.
            ASIO_UTP_OS64=$(find ${DIR}/build-os64 -type d -name asio_utp.framework \
                ! -path '*/EagerLinkingTBDs/*' -exec test -f '{}/asio_utp' ';' -print | head -1)
            ASIO_UTP_SIM=$(find ${DIR}/build-simulatorarm64 -type d -name asio_utp.framework \
                ! -path '*/EagerLinkingTBDs/*' -exec test -f '{}/asio_utp' ';' -print | head -1)
            if [[ -d "${ASIO_UTP_OS64}" && -d "${ASIO_UTP_SIM}" ]]; then
                # Bundle the dSYMs (generated next to each framework) so the
                # xcframework carries symbols for crash symbolication, matching
                # ouinet.xcframework.
                ASIO_UTP_XCF_ARGS=(-framework "${ASIO_UTP_OS64}")
                [[ -d "${ASIO_UTP_OS64}.dSYM" ]] && \
                    ASIO_UTP_XCF_ARGS+=(-debug-symbols "${ASIO_UTP_OS64}.dSYM")
                ASIO_UTP_XCF_ARGS+=(-framework "${ASIO_UTP_SIM}")
                [[ -d "${ASIO_UTP_SIM}.dSYM" ]] && \
                    ASIO_UTP_XCF_ARGS+=(-debug-symbols "${ASIO_UTP_SIM}.dSYM")
                rm -rf ${DIR}/${OUTPUT_DIR}/asio_utp.xcframework
                xcodebuild -create-xcframework \
                    "${ASIO_UTP_XCF_ARGS[@]}" \
                    -output ${DIR}/${OUTPUT_DIR}/asio_utp.xcframework
            else
                echo "ERROR: asio_utp.framework not found for both platforms" \
                     "(os64='${ASIO_UTP_OS64}' sim='${ASIO_UTP_SIM}'); build both before combining" >&2
                exit 1
            fi

            # ouinet.framework also loads ouinet_common as a shared library at
            # runtime (@rpath/ouinet_common.framework/ouinet_common). Like
            # asio_utp it is built as its own framework (see CMakeLists.txt) and
            # shipped in a companion xcframework that the app must embed & sign
            # alongside ouinet.xcframework.
            OUINET_COMMON_OS64=$(find ${DIR}/build-os64 -type d -name ouinet_common.framework \
                ! -path '*/EagerLinkingTBDs/*' -exec test -f '{}/ouinet_common' ';' -print | head -1)
            OUINET_COMMON_SIM=$(find ${DIR}/build-simulatorarm64 -type d -name ouinet_common.framework \
                ! -path '*/EagerLinkingTBDs/*' -exec test -f '{}/ouinet_common' ';' -print | head -1)
            if [[ -d "${OUINET_COMMON_OS64}" && -d "${OUINET_COMMON_SIM}" ]]; then
                OUINET_COMMON_XCF_ARGS=(-framework "${OUINET_COMMON_OS64}")
                [[ -d "${OUINET_COMMON_OS64}.dSYM" ]] && \
                    OUINET_COMMON_XCF_ARGS+=(-debug-symbols "${OUINET_COMMON_OS64}.dSYM")
                OUINET_COMMON_XCF_ARGS+=(-framework "${OUINET_COMMON_SIM}")
                [[ -d "${OUINET_COMMON_SIM}.dSYM" ]] && \
                    OUINET_COMMON_XCF_ARGS+=(-debug-symbols "${OUINET_COMMON_SIM}.dSYM")
                rm -rf ${DIR}/${OUTPUT_DIR}/ouinet_common.xcframework
                xcodebuild -create-xcframework \
                    "${OUINET_COMMON_XCF_ARGS[@]}" \
                    -output ${DIR}/${OUTPUT_DIR}/ouinet_common.xcframework
            else
                echo "ERROR: ouinet_common.framework not found for both platforms" \
                     "(os64='${OUINET_COMMON_OS64}' sim='${OUINET_COMMON_SIM}'); build both before combining" >&2
                exit 1
            fi
        else
            echo "ERROR: ${DIR}/build-iphonesimulator not found, please build before combining frameworks"
            exit 1
        fi
    else
        echo "ERROR: ${DIR}/build-iphonesimulator not found, please build before combining frameworks"
        exit 1
    fi
}

function add_framework_headers {
    local HEADERS_PATH=$1
    local OUTPUT_PATH=$2
    local FRAMEWORK_NAME="Ouinet"

    mkdir -p "${OUTPUT_PATH}/Headers"
    mkdir -p "${OUTPUT_PATH}/Modules"
    
    # Copy headers
    cp -R "${HEADERS_PATH}/"* "${OUTPUT_PATH}/Headers/"
    

    # Create module.modulemap
    cat > "${OUTPUT_PATH}/Modules/module.modulemap" << EOF
framework module ${FRAMEWORK_NAME} {
  umbrella "Headers"
  export *
  module * { export * }
}
EOF
}

######################################################################

# Parse modes and leave emulator arguments.

progname=$(basename "$0")
if [ "$1" = --help ]; then
    echo "Usage: $progname [MODE...] [-- EMULATOR_ARG...]"
    echo "Accepted values of MODE: $ALLOWED_MODES"
    echo "If no MODE is provided, assume \"$DEFAULT_MODES\"."
    exit 0
fi

while [ -n "$1" ] && [ "$1" != -- ]; do
    if ! echo "$ALLOWED_MODES" | grep -q "\b$1\b"; then
        echo "$progname: unknown mode \"$1\"; accepted modes: $ALLOWED_MODES" >&2
        exit 1
    fi
    MODES="$MODES $1"
    shift
done

if [ "$1" = -- ]; then
    shift  # leave the rest of arguments for the emulator
fi

if [ ! "$MODES" ]; then
    MODES="$DEFAULT_MODES"
fi

if check_mode clean; then
    clean
fi

if check_mode build; then
    if [ "$PLATFORM" == "COMBINED" ]; then
        combine
    else
        config
        build
    fi
    
fi
