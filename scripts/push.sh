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

pushd /sn640/gigahorse-toolchain
git push
popd

pushd external/NotDec-bin2llvm
git push
popd

pushd external/binarysub
git push
popd

# cons_generate 每轮 rebase 后都不会快进；只在上次推送的提交仍是远程值时覆盖
pushd binarysub-private
git push --force-with-lease am009 cons_generate
popd
