# リソース (.rc) の変換に、-I などの指定を渡さない
#
# windres は -I の値を引用符で囲まずに gcc へ渡すため、空白を含むフォルダではビルドが止まる。
# ここの .rc はヘッダーを読まず、参照するファイルは .rc と同じフォルダから見つかる。
set(CMAKE_RC_COMPILE_OBJECT "<CMAKE_RC_COMPILER> -O coff <SOURCE> <OBJECT>")
