#!/bin/bash
## Usage (Support x86 and arm64 architecture):
##	cd to the top of kernel source dir, then run
##		./dist/configs/configs-generate.sh
##		./dist/configs/configs-generate.sh clean

config_dir="generate-configs"

if (( $# == 1 )); then
	if [[ $1 == clean ]]; then
		rm -rf $config_dir
		exit 0
	fi
fi

mkdir -p $config_dir

arch_name=$( uname -m )
make tencentconfig
cp .config $config_dir/config-release.$arch_name
make tencentconfig debug.config
cp .config $config_dir/config-debug.$arch_name
make tencentconfig performance.config
cp .config $config_dir/config-performance.$arch_name
make tencentconfig tkci.config
cp .config $config_dir/config-tkci.$arch_name

## Using release config as default
cp -a $config_dir/config-release.$arch_name .config

if [[ $arch_name == aarch64 ]]; then
	## Stop the script.
	exit 0
else
	cp -a arch/x86/configs/config.pswitch $config_dir/config-pswitch.$arch_name
fi

if [ -z "$A64_CROSS" ]; then
	A64_CROSS=aarch64-linux-gnu-
fi

aarch64-linux-gnu-gcc -v 1>/dev/null 2>&1
if (( $? != 0 )); then
	echo "There isn't aarch64-linux-gnu-*, please run \"yum install -y binutils-aarch64-linux-gnu gcc-aarch64-linux-gnu\"."
	exit 1
fi

make ARCH=arm64 CROSS_COMPILE=$A64_CROSS tencentconfig
cp .config $config_dir/config-release.aarch64
make ARCH=arm64 CROSS_COMPILE=$A64_CROSS tencentconfig debug.config
cp .config $config_dir/config-debug.aarch64
make ARCH=arm64 CROSS_COMPILE=$A64_CROSS tencentconfig performance.config
cp .config $config_dir/config-performance.aarch64
make ARCH=arm64 CROSS_COMPILE=$A64_CROSS tencentconfig tkci.config
cp .config $config_dir/config-tkci.$arch_name

## Restore .config to config-release.x86_64
cp -a $config_dir/config-release.$arch_name .config
