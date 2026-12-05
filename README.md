# dmcurl

[![License](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![CI](https://github.com/choco-technologies/dmcurl/actions/workflows/ci.yml/badge.svg)](https://github.com/choco-technologies/dmcurl/actions/workflows/ci.yml)

libcurl-style "easy" HTTP/HTTPS client for DMOD.

## Description

dmcurl lets code written against libcurl run on DMOD. The subset dmf-get needs is
there - `curl_easy_init/setopt/getinfo/perform/cleanup/strerror` with the
libcurl option and result numbers - on top of [dmhttp](https://github.com/choco-technologies/dmhttp),
which does the HTTP/1.1 work (redirects, chunked framing, deadlines) and, through
[dmtls](https://github.com/choco-technologies/dmtls), verified HTTPS. dmcurl itself adds only
the blocking driver loop, option handling and the platform glue:

```
 curl_easy_*  (dmcurl_compat.h)            application / dmf-get
      |
   dmcurl  ---- dmcurl_platform_t ----+---- built-in: dmdns + dmtcp (+ dmrng for TLS)
      |                               '---- or your own (dmcurl_set_platform)
   dmhttp -> dmtls
```

One source can therefore be both a host tool and a DMOD module:

```c
#ifdef DMOD_MODULE
#include "dmcurl_compat.h"   /* curl_easy_* -> dmcurl_easy_* */
#else
#include <curl/curl.h>
#endif
```

Because the module's dependencies go into `dmcurl.dmd`, installing dmcurl with
dmf-get installs dmhttp, dmtls, dmdns and dmtcp with it.

Differences from libcurl worth knowing:

- Options: URL, WRITEFUNCTION, WRITEDATA, FOLLOWLOCATION, MAXREDIRS (at most 16),
  TIMEOUT (seconds, default 300; dmhttp needs a finite deadline), FAILONERROR, CAINFO.
  USERAGENT, NOPROGRESS, NOSIGNAL and CONNECTTIMEOUT are accepted and ignored
  (dmhttp sends fixed request headers). Anything else returns `CURLE_UNKNOWN_OPTION`.
- GET only; HTTPS to HTTP redirects are refused (dmhttp's policy).
- HTTPS trusts only the PEM bundle named by `CURLOPT_CAINFO` (default
  `/etc/ssl/cert.pem`, build option `DMCURL_DEFAULT_CA_FILE`); there is no system
  store and verification cannot be switched off. dmutc must know the time.
- TLS needs entropy. The built-in platform takes it from dmrng, which exists only
  for the stm32f4, stm32f7 and esp32s3 families; elsewhere HTTPS needs
  `dmcurl_set_platform()` with an `entropy` callback (plain HTTP always works).
- Without a write function the body is discarded (libcurl would write it to stdout).

## Building

### Using CMake

```bash
mkdir -p build
cd build
cmake ..
cmake --build .
```

CMake automatically uses an installed `dmod-dev` SDK. Without an SDK it fetches
dmod's `develop` branch from GitHub. With the SDK installed, a self-contained
module builds without a DMOD checkout or network access.

Pass `-DDMOD_DIR=/path/to/local/dmod` to select a local checkout, even when the
SDK is installed. The checkout needs its submodules: use `git clone --recursive`
or run `git submodule update --init --recursive` in an existing checkout.
To force the GitHub source build while an SDK is installed, pass
`-DDMOD_USE_INSTALLED_SDK=OFF`. Use separate build directories when switching
between source and installed SDK builds.

For an SDK in a custom prefix, pass `-DCMAKE_PREFIX_PATH=/path/to/prefix`.
Existing `DMOD_TOOLS_NAME` profiles also work with the SDK, for example
`-DDMOD_TOOLS_NAME=arch/armv7/cortex-m7` with the corresponding compiler
installed.

### Using Make

```bash
make DMOD_MODE=DMOD_MODULE DMOD_DIR=/path/to/dmod
```

The legacy Make integration uses a source checkout. For a `dmod-dev` installation,
use the CMake commands above.

## Testing

Tests are built automatically alongside the module (see `tests/`). Once built,
run them with `ctest`:

```bash
cd build
ctest --output-on-failure
```

`ctest` installs the test module's dependencies with `dmf-get` and then runs
it through `dmod_loader`. To run it manually instead:

```bash
export DMOD_DMF_DIR=$(pwd)/build/dmf
dmf-get install -d ${DMOD_DMF_DIR}/test_dmcurl-local.dmd -y
dmod_loader build/dmf/test_dmcurl.dmf
```

## Usage

```c
#include "dmcurl_compat.h"

static size_t on_data(void* data, size_t size, size_t count, void* user);

CURL* curl = curl_easy_init();
curl_easy_setopt(curl, CURLOPT_URL, "https://example.org/manifest.dmm");
curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_data);
curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
CURLcode result = curl_easy_perform(curl);
long status = 0;
curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
curl_easy_cleanup(curl);
```

The native API (`dmcurl_easy_*`, see `include/dmcurl.h`) is the same without the
macros. The transfer blocks the calling thread; give it the stack dmhttp asks for
(16 KiB when HTTPS is used).

## API

| Function | Description |
|----------|-------------|
| `dmcurl_global_init()` / `dmcurl_global_cleanup()` | Library lifecycle (cleanup drops the cached TLS configuration). |
| `dmcurl_set_platform()` | Replace the connector/entropy platform (NULL = built-in). |
| `dmcurl_easy_init()` / `_cleanup()` / `_reset()` | Handle lifecycle. |
| `dmcurl_easy_setopt()` / `_getinfo()` | Options and information. |
| `dmcurl_easy_perform()` | Run the transfer. |
| `dmcurl_easy_strerror()` | Text for a result code. |

See [include/dmcurl.h](include/dmcurl.h) for the full
declarations and [docs/api-reference.md](docs/api-reference.md) for the
complete reference.

## Documentation

See the `docs/` directory:

- **[api-reference.md](docs/api-reference.md)** - Complete API documentation

View documentation using `dmf-man dmcurl`.
## Project Structure

```
dmcurl/
├── docs/              # Documentation (markdown format)
├── include/           # Public headers
│   ├── dmcurl.h           # API + dmcurl_platform_t
│   └── dmcurl_compat.h    # curl_easy_* names for libcurl-style code
├── src/
│   ├── dmcurl.c           # handle, options, transfer loop over dmhttp
│   ├── dmcurl_net.c       # built-in platform: dmdns + dmtcp (+ dmrng)
│   └── dmcurl_net_none.c  # DMCURL_WITH_DMTCP=OFF
├── tests/
│   ├── CMakeLists.txt
│   └── dmcurl_test.c      # core over a scripted in-memory platform
├── CMakeLists.txt
├── Makefile
├── dmcurl.dmr
└── manifest.dmm
```

## Author

Patryk Kubiak

## License

MIT
