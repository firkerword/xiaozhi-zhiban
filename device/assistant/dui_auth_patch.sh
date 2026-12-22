#!/bin/sh
# DUI 授权兼容补丁（旧固件离线兼容）
# 用法：sh /var/upgrade/dui_auth_patch.sh
# 1) 从原厂 /usr/lib/libsair_asr.so 生成 /var/upgrade/libsair_asr.so（偏移 8816 打 4 字节 NOP）
# 2) 复制 saveprofile.txt 到 /tmp/saveprofile.txt
# 3) 在 test.sh 中补齐开机复制 saveprofile 的启动项
# 4) 校验补丁 MD5 并输出结果

STOCK=/usr/lib/libsair_asr.so
DST=/var/upgrade/libsair_asr.so
PROFILE=/var/upgrade/saveprofile.txt
TSH=/var/upgrade/test.sh
EXPECT_ORIG_MD5=8eb8bd958345bd33bb8b4b0d5a5a9d8d
EXPECT_PATCHED_MD5=abd002f7a873d03860933588f6e08572

echo "=== DUI auth compatibility patch ==="

DST_MD5=$(md5sum "$DST" 2>/dev/null | awk '{print $1}')
if [ "$DST_MD5" = "$EXPECT_PATCHED_MD5" ]; then
  echo "libsair_asr.so: already patched ($DST_MD5)"
elif [ -f "$STOCK" ]; then
  H=$(dd if="$STOCK" bs=1 skip=8816 count=4 2>/dev/null | md5sum | awk '{print $1}')
  if [ "$H" = "$EXPECT_ORIG_MD5" ]; then
    cp -f "$STOCK" "$DST" || { echo "ERROR: copy stock lib failed"; exit 1; }
    chmod 755 "$DST"
    printf '\000\000\240\341' | dd of="$DST" bs=1 seek=8816 conv=notrunc 2>/dev/null || {
      echo "ERROR: patch stock lib failed"; exit 1;
    }
  else
    echo "WARN: stock lib pattern mismatch ($H) and no patched lib present"
  fi
else
  echo "WARN: $STOCK missing"
fi

MD5=$(md5sum "$DST" 2>/dev/null | awk '{print $1}')
if [ "$MD5" = "$EXPECT_PATCHED_MD5" ]; then
  echo "libsair_asr.so: OK ($MD5)"
else
  echo "libsair_asr.so: WARN ($MD5)"
fi

if [ -f "$PROFILE" ]; then
  cp -f "$PROFILE" /tmp/saveprofile.txt && echo "saveprofile.txt: copied to /tmp/saveprofile.txt"
else
  echo "saveprofile.txt: not found at $PROFILE"
fi

if [ -f "$TSH" ] && ! grep -qF 'saveprofile.txt /tmp/saveprofile.txt' "$TSH" 2>/dev/null; then
  printf '\n# DUI auth profile copy\n[ -f /var/upgrade/saveprofile.txt ] && cp -f /var/upgrade/saveprofile.txt /tmp/saveprofile.txt\n' >> "$TSH"
  chmod 755 "$TSH" 2>/dev/null || true
  echo "test.sh: profile copy line added"
else
  echo "test.sh: profile copy line already present"
fi

echo "=== done; run 'kill -9 \$(pidof sair)' to restart assistant if needed ==="
