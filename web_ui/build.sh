#!/bin/bash

if [ $# -eq 1 ]
then
  TGT_DIR=$1
else
  TGT_DIR=.
fi

# Allow firmware builds in environments without Node (e.g. the espressif/idf
# container) to reuse a dist/ produced beforehand on a machine that has it.
if ! command -v npm >/dev/null 2>&1; then
  if [ -d "$TGT_DIR/dist" ] && [ -n "$(ls -A "$TGT_DIR/dist" 2>/dev/null)" ]; then
    echo "web_ui/build.sh: npm not available, using existing dist/" >&2
    exit 0
  fi
  echo "web_ui/build.sh: npm not available and no prebuilt dist/" >&2
  exit 1
fi

npm install --prefix $TGT_DIR
npm run --prefix $TGT_DIR build
find $TGT_DIR/dist -type f -name '*.js' -delete
find $TGT_DIR/dist -type f -name '*.css' -delete
find $TGT_DIR/dist -type f -name '*.ico' -delete
find $TGT_DIR/dist -type f -name '*.html' -delete
find $TGT_DIR/dist -type f -name '*.png' -delete
find $TGT_DIR/dist -type f -name 'mockServiceWorker.*' -delete
