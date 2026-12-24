# Source this file to get idf.py and the ESP-IDF Python environment:  . tools/env.sh
# The system python3 must come first: ESP-IDF refuses to run from another virtual environment.
export PATH=/usr/bin:/bin:$PATH
. "${IDF_PATH_OVERRIDE:-$HOME/esp/esp-idf-v5.5.7}/export.sh"
