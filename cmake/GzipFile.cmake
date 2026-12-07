# cmake -DIN=file -DOUT=file.gz -P GzipFile.cmake: gzip one file (the type
# libraries in data/types are text in the repo and embedded compressed).
file(ARCHIVE_CREATE OUTPUT "${OUT}" PATHS "${IN}" FORMAT raw COMPRESSION GZip)
