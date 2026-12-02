#!/bin/bash
# A simple script to run clang-format over the source code

# Get the directory of this script, then go up one level to the module root
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." &> /dev/null && pwd)"

echo "Formatting source files in $SCRIPT_DIR/src, $SCRIPT_DIR/include and $SCRIPT_DIR/drivers..."

# Find all .c and .h files in src/, include/ and drivers/ and format them in-place
if [ -d "$SCRIPT_DIR/src" ] || [ -d "$SCRIPT_DIR/include" ] || [ -d "$SCRIPT_DIR/drivers" ]; then
    find "$SCRIPT_DIR/src" "$SCRIPT_DIR/include" "$SCRIPT_DIR/drivers" -type f \( -name "*.c" -o -name "*.h" \) 2>/dev/null -exec clang-format --style="{IndentWidth: 4, ColumnLimit: 120, MaxEmptyLinesToKeep: 2}" -i {} +
fi

echo "Formatting complete!"
