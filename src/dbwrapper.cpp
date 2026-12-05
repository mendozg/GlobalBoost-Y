// Copyright (c) 2012-2022 The Bitcoin Core developers
// Copyright (c) 2026 The GlobalBoost-Y developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <dbwrapper.h>

#include <logging.h>
#include <random.h>
#include <tinyformat.h>
#include <util/fs.h>
#include <util/fs_helpers.h>
#include <util/strencodings.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

void lmdb_handle_error(int rc, const char* operation)
{
    if (rc == MDB_SUCCESS) return;
    const std::string errmsg = strprintf("Fatal LMDB error during %s: %s (%d)", operation, mdb_strerror(rc), rc);
    LogPrintf("%s\n", errmsg);
    throw dbwrapper_error(errmsg);
}

CDBIterator::CDBIterator(const CDBWrapper& _parent, MDB_txn* txn, MDB_cursor* cursor)
    : parent(_parent), m_txn(txn), m_cursor(cursor) {}

CDBIterator::~CDBIterator()
{
    if (m_cursor) mdb_cursor_close(m_cursor);
    if (m_txn) mdb_txn_abort(m_txn);
}

void CDBIterator::SeekToFirst()
{
    int rc = mdb_cursor_get(m_cursor, &m_key, &m_value, MDB_FIRST);
    if (rc == MDB_SUCCESS) m_valid = true;
    else if (rc == MDB_NOTFOUND) m_valid = false;
    else lmdb_handle_error(rc, "seek first");
}

void CDBIterator::Next()
{
    if (!m_valid) return;
    int rc = mdb_cursor_get(m_cursor, &m_key, &m_value, MDB_NEXT);
    if (rc == MDB_SUCCESS) m_valid = true;
    else if (rc == MDB_NOTFOUND) m_valid = false;
    else lmdb_handle_error(rc, "iterator next");
}

CDBWrapper::CDBWrapper(const DBParams& params)
    : m_name{fs::PathToString(params.path.stem())}, m_path{params.path}, m_is_memory{params.memory_only}
{
    if (params.memory_only) {
        throw dbwrapper_error("LMDB memory-only databases are not supported; use a temporary filesystem-backed directory");
    }

    if (params.wipe_data) {
        if (fs::exists(params.path)) {
            fs::remove_all(params.path);
        }
    }
    TryCreateDirectories(params.path);

    int rc = mdb_env_create(&m_env);
    if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "create environment");

    // LMDB map size is independent of the legacy LevelDB cache setting.
    // Derive a 1 TiB address-space reservation and grow on MDB_MAP_FULL.
    mdb_env_set_mapsize(m_env, std::max<uint64_t>(params.cache_bytes, 16ULL * 1024 * 1024) * 1024ULL);
    mdb_env_set_maxdbs(m_env, 1);

    rc = mdb_env_open(m_env, fs::PathToString(params.path).c_str(), MDB_NOSUBDIR, 0644);
    if (rc != MDB_SUCCESS) {
        mdb_env_close(m_env);
        m_env = nullptr;
        lmdb_handle_error(rc, "open environment");
    }

    MDB_txn* txn{nullptr};
    rc = mdb_txn_begin(m_env, nullptr, 0, &txn);
    if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "begin open transaction");

    rc = mdb_dbi_open(txn, nullptr, MDB_CREATE, &m_dbi);
    if (rc != MDB_SUCCESS) {
        mdb_txn_abort(txn);
        lmdb_handle_error(rc, "open database");
    }

    rc = mdb_txn_commit(txn);
    if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "commit open transaction");

    if (params.options.force_compact) {
        LogPrintf("LMDB force_compact is unsupported; LMDB uses copy-on-write pages and no offline compaction is required\n");
    }

    obfuscate_key = std::vector<unsigned char>(OBFUSCATE_KEY_NUM_BYTES, '\000');
    bool key_exists = Read(OBFUSCATE_KEY_KEY, obfuscate_key);

    if (!key_exists && params.obfuscate && IsEmpty()) {
        std::vector<unsigned char> new_key = CreateObfuscateKey();
        Write(OBFUSCATE_KEY_KEY, new_key);
        obfuscate_key = new_key;
        LogPrintf("Wrote new obfuscate key for %s: %s\n", fs::PathToString(params.path), HexStr(obfuscate_key));
    }

    LogPrintf("Using LMDB obfuscation key for %s: %s\n", fs::PathToString(params.path), HexStr(obfuscate_key));
}

CDBWrapper::~CDBWrapper()
{
    if (m_env) {
        mdb_dbi_close(m_env, m_dbi);
        mdb_env_close(m_env);
        m_env = nullptr;
    }
}

bool CDBWrapper::WriteBatch(CDBBatch& batch, bool fSync)
{
    MDB_txn* txn{nullptr};
    int rc = mdb_txn_begin(m_env, nullptr, 0, &txn);
    if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "begin write transaction");

    for (const auto& operation : batch.operations) {
        MDB_val key{operation.key.size(), const_cast<std::byte*>(operation.key.data())};
        if (operation.type == CDBBatch::OperationType::PUT) {
            MDB_val value{operation.value.size(), const_cast<std::byte*>(operation.value.data())};
            rc = mdb_put(txn, m_dbi, &key, &value, 0);
        } else {
            rc = mdb_del(txn, m_dbi, &key, nullptr);
            if (rc == MDB_NOTFOUND) rc = MDB_SUCCESS;
        }
        if (rc != MDB_SUCCESS) {
            mdb_txn_abort(txn);
            lmdb_handle_error(rc, "apply write batch");
        }
    }

    rc = mdb_txn_commit(txn);
    if (rc != MDB_SUCCESS) lmdb_handle_error(rc, fSync ? "synchronous commit" : "commit");
    return true;
}

size_t CDBWrapper::DynamicMemoryUsage() const
{
    MDB_envinfo info{};
    mdb_env_info(m_env, &info);
    return static_cast<size_t>(info.me_mapsize);
}

const std::string CDBWrapper::OBFUSCATE_KEY_KEY("\000obfuscate_key", 14);
const unsigned int CDBWrapper::OBFUSCATE_KEY_NUM_BYTES = 8;

std::vector<unsigned char> CDBWrapper::CreateObfuscateKey() const
{
    std::vector<uint8_t> ret(OBFUSCATE_KEY_NUM_BYTES);
    GetRandBytes(ret);
    return ret;
}

bool CDBWrapper::IsEmpty()
{
    std::unique_ptr<CDBIterator> it(NewIterator());
    it->SeekToFirst();
    return !it->Valid();
}

CDBIterator* CDBWrapper::NewIterator()
{
    MDB_txn* txn{nullptr};
    int rc = mdb_txn_begin(m_env, nullptr, MDB_RDONLY, &txn);
    if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "begin read transaction for iterator");

    MDB_cursor* cursor{nullptr};
    rc = mdb_cursor_open(txn, m_ddi, &cursor);
    if (rc != MDB_SUCCESS) {
        mdb_txn_abort(txn);
        lmdb_handle_error(rc, "open iterator cursor");
    }
    return new CDBIterator(*this, txn, cursor);
}

namespace dbwrapper_private {
const std::vector<unsigned char>& GetObfuscateKey(const CDBWrapper& w)
{
    return w.obfuscate_key;
}
}
