#include "hash.h"

#include <stdio.h>

#include "debug.h"
#include "fsutil.h"

#include <mbedtls/md5.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>

// The image builds mbedTLS 3.6 for the 3DS; in 2.28 the int-returning
// SHA-256 calls carry a _ret suffix, which 3.x dropped.  The host tests may
// build against a host mbedTLS of either.
#if MBEDTLS_VERSION_MAJOR >= 3
#define mbedtls_sha256_starts_ret mbedtls_sha256_starts
#define mbedtls_sha256_update_ret mbedtls_sha256_update
#define mbedtls_sha256_finish_ret mbedtls_sha256_finish
#endif

std::string computeMd5Hex(const std::string &path)
{
    FILE *fp = openForReading(path);
    if (!fp)
    {
        // An empty tag reads as "this provider cannot hash locally", so the
        // engine simply stops content-checking this file.
        debugErrno("hashing", path);
        return "";
    }

    mbedtls_md5_context ctx;
    mbedtls_md5_init(&ctx);
    mbedtls_md5_starts(&ctx);

    unsigned char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        mbedtls_md5_update(&ctx, buf, n);
    // A short read makes the hash wrong rather than absent, which the engine
    // then reads as "the file changed" on every run.
    if (ferror(fp))
        debugErrno("reading while hashing", path);
    fclose(fp);

    unsigned char digest[16];
    mbedtls_md5_finish(&ctx, digest);
    mbedtls_md5_free(&ctx);

    char hex[33];
    for (int i = 0; i < 16; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return std::string(hex, 32);
}

std::string computeDropboxHash(const std::string &path)
{
    FILE *fp = openForReading(path);
    if (!fp)
    {
        debugErrno("hashing", path);
        return "";
    }

    const size_t BLOCK_SIZE = 4 * 1024 * 1024;

    // The file is hashed one 4 MiB block at a time and only the digests are
    // kept, so nothing larger than the read buffer is ever held in memory.
    mbedtls_sha256_context overall;
    mbedtls_sha256_context block;
    mbedtls_sha256_init(&overall);
    mbedtls_sha256_init(&block);
    mbedtls_sha256_starts_ret(&overall, 0);
    mbedtls_sha256_starts_ret(&block, 0);

    unsigned char buf[16384];
    unsigned char digest[32];
    size_t inBlock = 0;
    size_t n;

    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
    {
        size_t offset = 0;
        while (offset < n)
        {
            size_t take = n - offset;
            if (take > BLOCK_SIZE - inBlock)
                take = BLOCK_SIZE - inBlock;

            mbedtls_sha256_update_ret(&block, buf + offset, take);
            offset += take;
            inBlock += take;

            if (inBlock == BLOCK_SIZE)
            {
                mbedtls_sha256_finish_ret(&block, digest);
                mbedtls_sha256_update_ret(&overall, digest, sizeof(digest));
                mbedtls_sha256_starts_ret(&block, 0);
                inBlock = 0;
            }
        }
    }
    if (ferror(fp))
        debugErrno("reading while hashing", path);
    fclose(fp);

    // Trailing partial block.  An empty file contributes no block digest at
    // all, which is what Dropbox reports for it.
    if (inBlock > 0)
    {
        mbedtls_sha256_finish_ret(&block, digest);
        mbedtls_sha256_update_ret(&overall, digest, sizeof(digest));
    }

    mbedtls_sha256_finish_ret(&overall, digest);
    mbedtls_sha256_free(&block);
    mbedtls_sha256_free(&overall);

    char hex[65];
    for (int i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return std::string(hex, 64);
}
