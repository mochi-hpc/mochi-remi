/*
 * (C) 2026 The University of Chicago
 *
 * See COPYRIGHT in top-level directory.
 */
/*
 * Error paths of the chunked (REMI_USE_ABTIO) protocol, which end with the
 * provider discarding the pending operation. Client and provider live in the
 * same process and no bulk transfer is involved.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <abt-io.h>
#include <thallium.hpp>
#include <thallium/serialization/stl/pair.hpp>
#include <thallium/serialization/stl/tuple.hpp>
#include <thallium/serialization/stl/vector.hpp>
#include "remi/remi-client.h"
#include "remi/remi-server.h"
#include "remi-fileset.hpp"
#include "uuid-util.hpp"

namespace tl = thallium;

#define CHECK(cond)                                                     \
    do {                                                                \
        if(!(cond)) {                                                   \
            fprintf(stderr, "%s:%d: check failed: %s\n",                \
                    __FILE__, __LINE__, #cond);                         \
            exit(EXIT_FAILURE);                                         \
        }                                                               \
    } while(0)

static const uint16_t    PROVIDER_ID = 1;
static const std::size_t FILE_SIZE   = 8192;

static int before_migration(remi_fileset_t, void*) { return 0; }

/* The destination cannot be written entirely: migrate_end reports it. */
static void test_write_failure(remi_provider_handle_t ph,
        const std::string& src_dir, const std::string& dst_dir)
{
    remi_fileset_t fileset = REMI_FILESET_NULL;
    CHECK(remi_fileset_create("test", src_dir.c_str(), &fileset) == REMI_SUCCESS);
    CHECK(remi_fileset_set_provider_id(fileset, PROVIDER_ID) == REMI_SUCCESS);
    CHECK(remi_fileset_register_file(fileset, "file") == REMI_SUCCESS);

    // make the provider's write stop half-way through the file
    struct rlimit old_limit, new_limit;
    CHECK(getrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    new_limit          = old_limit;
    new_limit.rlim_cur = FILE_SIZE / 2;
    CHECK(setrlimit(RLIMIT_FSIZE, &new_limit) == 0);

    int status = 0;
    int ret = remi_fileset_migrate(ph, fileset, dst_dir.c_str(),
            REMI_KEEP_SOURCE, REMI_USE_ABTIO, &status);

    CHECK(setrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    CHECK(ret == REMI_ERR_IO);

    remi_fileset_free(fileset);
    CHECK(unlink((dst_dir + "/file").c_str()) == 0);
}

/* A client sending the RPCs itself, to send chunks REMI's client never would. */
struct raw_client {

    tl::engine           engine;
    tl::provider_handle  ph;
    tl::remote_procedure start;
    tl::remote_procedure write;
    tl::remote_procedure end;

    raw_client(margo_instance_id mid)
    : engine(mid)
    , ph(engine.self(), PROVIDER_ID)
    , start(engine.define("remi_migrate_start"))
    , write(engine.define("remi_migrate_write"))
    , end(engine.define("remi_migrate_end")) {}

    uuid start_migration(const std::string& dst_dir) {
        remi_fileset fileset;
        fileset.m_class       = "test";
        fileset.m_provider_id = PROVIDER_ID;
        fileset.m_root        = dst_dir + "/";
        fileset.m_files       = {"file"};
        std::vector<std::size_t> sizes = {FILE_SIZE};
        std::vector<mode_t>      modes = {0600};
        std::tuple<int32_t,int32_t,uuid> result = start.on(ph)(fileset, sizes, modes);
        CHECK(std::get<0>(result) == REMI_SUCCESS);
        return std::get<2>(result);
    }
};

/* An invalid chunk makes migrate_write discard the operation. */
static void test_invalid_chunk(raw_client& client, const std::string& dst_dir,
        uint32_t file_number, std::size_t offset)
{
    std::vector<char> data(16, 'x');
    uuid op_id = client.start_migration(dst_dir);

    int ret = client.write.on(client.ph)(op_id, file_number, offset, data);
    CHECK(ret == REMI_ERR_IO);

    ret = client.write.on(client.ph)(op_id, (uint32_t)0, (std::size_t)0, data);
    CHECK(ret == REMI_ERR_INVALID_OPID);
    std::pair<int32_t,int32_t> result = client.end.on(client.ph)(op_id);
    CHECK(result.first == REMI_ERR_INVALID_OPID);

    CHECK(unlink((dst_dir + "/file").c_str()) == 0);
}

/* Same, while other chunks of the same operation are waiting to be written. */
static void test_invalid_chunk_with_pending_writes(raw_client& client,
        const std::string& dst_dir)
{
    std::vector<char> data(FILE_SIZE, 'x');
    uuid op_id = client.start_migration(dst_dir);

    std::vector<tl::async_response> responses;
    for(uint32_t file_number : {0, 1, 0, 0}) {
        responses.push_back(client.write.on(client.ph).async(
                    op_id, file_number, (std::size_t)0, data));
    }
    for(std::size_t i = 0; i < responses.size(); i++) {
        int ret = responses[i].wait();
        if(i == 1)
            CHECK(ret == REMI_ERR_IO);
        else
            CHECK(ret == REMI_SUCCESS || ret == REMI_ERR_INVALID_OPID);
    }

    CHECK(unlink((dst_dir + "/file").c_str()) == 0);
}

int main(void)
{
    signal(SIGXFSZ, SIG_IGN);

    char tmp[] = "/tmp/remi-test-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    std::string src_dir = std::string(tmp) + "/src";
    std::string dst_dir = std::string(tmp) + "/dst";
    CHECK(mkdir(src_dir.c_str(), 0700) == 0);
    CHECK(mkdir(dst_dir.c_str(), 0700) == 0);
    std::string src_file = src_dir + "/file";
    FILE* f = fopen(src_file.c_str(), "w");
    CHECK(f != NULL);
    std::vector<char> content(FILE_SIZE, 'a');
    CHECK(fwrite(content.data(), 1, content.size(), f) == content.size());
    CHECK(fclose(f) == 0);

    margo_instance_id mid = margo_init("na+sm", MARGO_SERVER_MODE, 0, 0);
    CHECK(mid != MARGO_INSTANCE_NULL);
    abt_io_instance_id abtio = abt_io_init(1);
    CHECK(abtio != ABT_IO_INSTANCE_NULL);

    remi_provider_t provider = REMI_PROVIDER_NULL;
    CHECK(remi_provider_register(mid, abtio, PROVIDER_ID, ABT_POOL_NULL,
                &provider) == REMI_SUCCESS);
    CHECK(remi_provider_register_provider_migration_class(provider, "test",
                PROVIDER_ID, before_migration, NULL, NULL, NULL) == REMI_SUCCESS);

    remi_client_t client = REMI_CLIENT_NULL;
    CHECK(remi_client_init(mid, ABT_IO_INSTANCE_NULL, &client) == REMI_SUCCESS);
    hg_addr_t addr = HG_ADDR_NULL;
    CHECK(margo_addr_self(mid, &addr) == HG_SUCCESS);
    remi_provider_handle_t ph = REMI_PROVIDER_HANDLE_NULL;
    CHECK(remi_provider_handle_create(client, addr, PROVIDER_ID, &ph) == REMI_SUCCESS);

    test_write_failure(ph, src_dir, dst_dir);
    {
        raw_client raw(mid);
        test_invalid_chunk(raw, dst_dir, 1, 0);         // no such file
        test_invalid_chunk(raw, dst_dir, 0, FILE_SIZE); // past the end
        test_invalid_chunk_with_pending_writes(raw, dst_dir);
    }

    CHECK(remi_provider_handle_release(ph) == REMI_SUCCESS);
    CHECK(margo_addr_free(mid, addr) == HG_SUCCESS);
    CHECK(remi_client_finalize(client) == REMI_SUCCESS);
    CHECK(remi_provider_destroy(provider) == REMI_SUCCESS);
    abt_io_finalize(abtio);
    margo_finalize(mid);

    CHECK(unlink(src_file.c_str()) == 0);
    CHECK(rmdir(src_dir.c_str()) == 0);
    CHECK(rmdir(dst_dir.c_str()) == 0);
    CHECK(rmdir(tmp) == 0);
    return 0;
}
