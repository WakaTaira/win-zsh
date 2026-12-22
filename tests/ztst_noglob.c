/* ztst_noglob.c - MinGW の CRT による引数のワイルドカード展開を止める (展開はシェルの仕事であるため) */
int _CRT_glob = 0;
int _dowildcard = 0;
