#!/bin/bash
# Package the staged native libraries and resources into an APK.
# usage: build_apk.sh [debug|release]   (default debug)
set -euo pipefail
. "$(dirname "$0")/env.sh"
VARIANT="${1:-debug}"
TASK="assemble$(tr '[:lower:]' '[:upper:]' <<< "${VARIANT:0:1}")${VARIANT:1}"

[ -f "$JNILIBS/libmain.so" ] || { echo "no libmain.so staged - run build_native.sh"; exit 1; }

# Preview builds: the version code is the commit time in minutes (since
# 2023-11-14), so it grows with every commit and a local build and a CI build
# of the same commit agree; Android refuses to install a lower one over a
# higher one. The label names the commit.
if [ "$VARIANT" = preview ] && git -C "$REPO" rev-parse HEAD >/dev/null 2>&1; then
  if [ -z "${ORG_GRADLE_PROJECT_libertyVersionCode:-}" ]; then
    export ORG_GRADLE_PROJECT_libertyVersionCode=$(( ($(git -C "$REPO" log -1 --format=%ct) - 1700000000) / 60 ))
  fi
  if [ -z "${ORG_GRADLE_PROJECT_libertyBuildLabel:-}" ]; then
    export ORG_GRADLE_PROJECT_libertyBuildLabel="$(git -C "$REPO" rev-parse --short HEAD)"
  fi
  echo "== preview $ORG_GRADLE_PROJECT_libertyBuildLabel, version code $ORG_GRADLE_PROJECT_libertyVersionCode"
fi

cat > "$APP_DIR/local.properties" <<EOF
sdk.dir=$(cygpath -m "$ANDROID_HOME" 2>/dev/null || echo "$ANDROID_HOME")
EOF

cd "$APP_DIR"
./gradlew --no-daemon "$TASK"
ls -la "$APP_DIR/app/build/outputs/apk/$VARIANT/"
