'use strict';

// Patches Samsung Emscripten 1.39.4.7 before Closure Compiler processes the generated JavaScript.
// Embind's original std::string reader temporarily writes a NUL byte one byte past the allocation.
// That byte can overlap allocator metadata and corrupt the heap when pthreads are active.
// UTF8ToString in this Emscripten version accepts an explicit byte count, so no terminator is needed.
//
// Usage: node tools/patch-embind-string.js [--check] <emscripten>/src/embind/embind.js
// Runs on the Node 12 that ships with the Samsung Emscripten SDK.

const fs = require('fs');

const ORIGINAL = `                //ensure null termination at one-past-end byte if not present yet
                var endChar = HEAPU8[value + 4 + length];
                var endCharSwap = 0;
                if(endChar != 0)
                {
                  endCharSwap = endChar;
                  HEAPU8[value + 4 + length] = 0;
                }

                var decodeStartPtr = value + 4;
                //looping here to support possible embedded '0' bytes
                for (var i = 0; i <= length; ++i) {
                  var currentBytePtr = value + 4 + i;
                  if(HEAPU8[currentBytePtr] == 0)
                  {
                    var stringSegment = UTF8ToString(decodeStartPtr);
                    if(str === undefined)
                      str = stringSegment;
                    else
                    {
                      str += String.fromCharCode(0);
                      str += stringSegment;
                    }
                    decodeStartPtr = currentBytePtr + 1;
                  }
                }

                if(endCharSwap != 0)
                  HEAPU8[value + 4 + length] = endCharSwap;
`;

const PATCHED = `                var decodeStartPtr = value + 4;
                //looping here to support possible embedded '0' bytes
                for (var i = 0; i <= length; ++i) {
                  var currentBytePtr = value + 4 + i;
                  if(i == length || HEAPU8[currentBytePtr] == 0)
                  {
                    var stringSegment = UTF8ToString(decodeStartPtr, currentBytePtr - decodeStartPtr);
                    if(str === undefined)
                      str = stringSegment;
                    else
                    {
                      str += String.fromCharCode(0);
                      str += stringSegment;
                    }
                    decodeStartPtr = currentBytePtr + 1;
                  }
                }
`;

function occurrences(source, needle) {
  let count = 0;
  let from = 0;
  for (;;) {
    const at = source.indexOf(needle, from);
    if (at < 0) return count;
    count++;
    from = at + needle.length;
  }
}

function patchEmbindString(source) {
  if (source.indexOf('_embind_register_std_string') < 0) {
    throw new Error('the target does not look like src/embind/embind.js');
  }

  const originalCount = occurrences(source, ORIGINAL);
  const patchedCount = occurrences(source, PATCHED);

  if (originalCount === 1 && patchedCount === 0) {
    return source.replace(ORIGINAL, PATCHED);
  }
  if (originalCount === 0 && patchedCount === 1) {
    return source;
  }

  throw new Error(
    'expected one original std::string reader or one already-patched reader; found ' +
    originalCount + ' original and ' + patchedCount + ' patched'
  );
}

module.exports = { patchEmbindString, ORIGINAL, PATCHED };

if (require.main === module) {
  const checkOnly = process.argv[2] === '--check';
  const file = process.argv[checkOnly ? 3 : 2];
  if (!file) {
    console.error('Usage: node patch-embind-string.js [--check] <emscripten>/src/embind/embind.js');
    process.exit(2);
  }
  try {
    const source = fs.readFileSync(file, 'utf8');
    const patched = patchEmbindString(source);
    if (checkOnly) {
      if (patched !== source) {
        throw new Error('the source is not patched; rebuild the Emscripten image');
      }
      console.log('[patch-embind-string.js] Verified patched Embind std::string conversion in ' + file);
    } else if (patched !== source) {
      fs.writeFileSync(file, patched);
      console.log('[patch-embind-string.js] Patched Embind std::string conversion in ' + file);
    } else {
      console.log('[patch-embind-string.js] Embind std::string conversion already patched in ' + file);
    }
  } catch (error) {
    console.error('[patch-embind-string.js] Unable to patch ' + file + ': ' + error.message);
    process.exit(1);
  }
}
