#!/bin/bash

git push

pushd external/NotDec-llvm2c
git push
popd

pushd external/NotDec-wasm2llvm
git push
popd

pushd external/NotDec-evm2llvm
git push
popd

# gigahorse 还没从 pc 迁移到本机，迁移到同路径后自然恢复推送
if [ -d /sn640/gigahorse-toolchain ]; then
	pushd /sn640/gigahorse-toolchain
	git push
	popd
fi

pushd external/NotDec-bin2llvm
git push
popd

pushd external/binarysub
git push
popd

# cons_generate 每轮 rebase 后都不会快进；只在上次推送的提交仍是远程值时覆盖
if [ -d binarysub-private ]; then
	pushd binarysub-private
	git push --force-with-lease am009 cons_generate
	popd
fi
