// Copyright (c) 2012-2022 The Bitcoin Core developers
// Copyright (c) 2026 The GlobalBoost-Y developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef GLOBALBOOST_DBWRAPPER_H
#define GLOBALBOOST_DBWRAPPER_H

#include <clientversion.h>
#include <logging.h>
#include <serialize.h>
#include <span.h>
#include <streams.h>
#include <util/fs.h>

#include <lmdb.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

static const size_t DBWRAPPER_PREALLOC_KEY_SIZE = 64;
static const size_t DBWRAPPER_PREALLOC_VALUE_SIZE = 1024;

struct DBOptions {
    bool force_compact = false;
};

struct DBParams {
    fs::path path;
    size_t cache_bytes;
    bool memory_only = false;
    bool wipe_data = false;
    bool obfuscate = false;
    DBOptions options{};
};

class dbwrapper_error : public std::runtime_error {
public:
    explicit dbwrapper_error(const std::string& msg) : std::runtime_error(msg) {}
};

class CDBWrapper;

void lmdb_handle_error(int rc, const char* operation);

namespace dbwrapper_private {
const std::vector<unsigned char>& GetObfuscateKey(const CDBWrapper& w);
}

class CDBBatch {
    friend class CDBWrapper;

private:
    enum class OperationType : uint8_t { PUT, DELETE };

    struct Operation {
        OperationType type;
        std::vector<std::byte> key;
        std::vector<std::byte> value;
    };

    const CDBWrapper& parent;
    std::vector<Operation> operations;
    DataStream ssKey{};
    CDataStream ssValue;
    size_t size_estimate{0};

public:
    explicit CDBBatch(const CDBWrapper& _parent)
        : parent(_parent), ssValue(SER_DISK, CLIENT_VERSION) {}

    void Clear()
    {
        operations.clear();
        ssKey.clear();
        ssValue.clear();
        size_estimate = 0;
    }

    template <typename K, typename V>
    void Write(const K& key, const V& value)
    {
        ssKey.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey << key;

        ssValue.reserve(DBWRAPPER_PREALLOC_VALUE_SIZE);
        ssValue << value;
        ssValue.Xor(dbwrapper_private::GetObfuscateKey(parent));

        operations.push_back(Operation{
            OperationType::PUT,
            std::vector<std::byte>(reinterpret_cast<const std::byte*>(ssKey.data()),
                                   reinterpret_cast<const std::byte*>(ssKey.data()) + ssKey.size()),
            std::vector<std::byte>(reinterpret_cast<const std::byte*>(ssValue.data()),
                                   reinterpret_cast<const std::byte*>(ssValue.data()) + ssValue.size())
        });

        size_estimate += ssKey.size() + ssValue.size();
        ssKey.clear();
        ssValue.clear();
    }

    template <typename K>
    void Erase(const K& key)
    {
        ssKey.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey << key;

        operations.push_back(Operation{
            OperationType::DELETE,
            std::vector<std::byte>(reinterpret_cast<const std::byte*>(ssKey.data()),
                                   reinterpret_cast<const std::byte*>(ssKey.data()) + ssKey.size()),
            {}
        });

        size_estimate += ssKey.size();
        ssKey.clear();
    }

    size_t SizeEstimate() const { return size_estimate; }
};

class CDBIterator {
    friend class CDBWrapper;

private:
    const CDBWrapper& parent;
    MDB_txn* m_txn{nullptr};
    MDB_cursor* m_cursor{nullptr};
    MDB_val m_key{};
    MDB_val m_value{};
    bool m_valid{false};

    CDBIterator(const CDBWrapper& _parent, MDB_txn* txn, MDB_cursor* cursor);

public:
    ~CDBIterator();
    CDBIterator(const CDBIterator&) = delete;
    CDBIterator& operator=(const CDBIterator&) = delete;

    bool Valid() const { return m_valid; }
    void SeekToFirst();

    template <typename K>
    void Seek(const K& key)
    {
        DataStream ssKey{};
        ssKey.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey << key;

        MDB_val target{ssKey.size(), ssKey.data()};
        int rc = mdb_cursor_get(m_cursor, &target, &m_value, MDB_SET_RANGE);
        if (rc == MDB_SUCCESS) {
            m_key = target;
            m_valid = true;
        } else if (rc == MDB_NOTFOUND) {
            m_valid = false;
        } else {
            lmdb_handle_error(rc, "cursor seek");
        }
    }

    void Next();

    template <typename K>
    bool GetKey(K& key)
    {
        if (!m_valid) return false;
        try {
            DataStream ssKey{MakeByteSpan(reinterpret_cast<unsigned char*>(m_key.mv_data), m_key.mv_size)};
            ssKey >> key;
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    template <typename V>
    bool GetValue(V& value)
    {
        if (!m_valid) return false;
        try {
            CDataStream ssValue{
                MakeByteSpan(reinterpret_cast<unsigned char*>(m_value.mv_data), m_value.mv_size),
                SER_DISK, CLIENT_VERSION
            };
            ssValue.Xor(dbwrapper_private::GetObfuscateKey(parent));
            ssValue >> value;
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }
};

class CDBWrapper {
    friend const std::vector<unsigned char>& dbwrapper_private::GetObfuscateKey(const CDBWrapper& w);
    friend class CDBIterator;

private:
    MDB_env* m_env{nullptr};
    MDB_dbi m_dbi{0};
    std::string m_name;
    std::vector<unsigned char> obfuscate_key;
    static const std::string OBFUSCATE_KEY_KEY;
    static const unsigned int OBFUSCATE_KEY_NUM_BYTES;
    const fs::path m_path;
    bool m_is_memory;

    std::vector<unsigned char> CreateObfuscateKey() const;

public:
    explicit CDBWrapper(const DBParams& params);
    ~CDBWrapper();

    CDBWrapper(const CDBWrapper&) = delete;
    CDBWrapper& operator=(const CDBWrapper&) = delete;

    template <typename K, typename V>
    bool Read(const K& key, V& value) const
    {
        DataStream ssKey{};
        ssKey.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey << key;
        MDB_val db_key{ssKey.size(), ssKey.data()};
        MDB_val db_value{};

        MDB_txn* txn{nullptr};
        int rc = mdb_txn_begin(m_env, nullptr, MDB_RDONLY, &txn);
        if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "begin read transaction");

        rc = mdb_get(txn, m_dbi, &db_key, &db_value);
        if (rc == MDB_NOTFOUND) {
            mdb_txn_abort(txn);
            return false;
        }
        if (rc != MDB_SUCCESS) {
            mdb_txn_abort(txn);
            lmdb_handle_error(rc, "read");
        }

        try {
            CDataStream ssValue{
                MakeByteSpan(reinterpret_cast<unsigned char*>(db_value.mv_data), db_value.mv_size),
                SER_DISK, CLIENT_VERSION
            };
            ssValue.Xor(obfuscate_key);
            ssValue >> value;
        } catch (const std::exception&) {
            mdb_txn_abort(txn);
            return false;
        }

        mdb_txn_abort(txn);
        return true;
    }

    template <typename K, typename V>
    bool Write(const K& key, const V& value, bool fSync = false)
    {
        CDBBatch batch(*this);
        batch.Write(key, value);
        return WriteBatch(batch, fSync);
    }

    std::optional<fs::path> StoragePath()
    {
        return m_is_memory ? std::optional<fs::path>{} : std::optional<fs::path>{m_path};
    }

    template <typename K>
    bool Exists(const K& key) const
    {
        DataStream ssKey{};
        ssKey.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey << key;
        MDB_val db_key{ssKey.size(), ssKey.data()};
        MDB_val db_value{};

        MDB_txn* txn{nullptr};
        int rc = mdb_txn_begin(m_env, nullptr, MDB_RDONLY, &txn);
        if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "begin read transaction");
        rc = mdb_get(txn, m_dbi, &db_key, &db_value);
        mdb_txn_abort(txn);

        if (rc == MDB_NOTFOUND) return false;
        if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "exists");
        return true;
    }

    template <typename K>
    bool Erase(const K& key, bool fSync = false)
    {
        CDBBatch batch(*this);
        batch.Erase(key);
        return WriteBatch(batch, fSync);
    }

    bool WriteBatch(CDBBatch& batch, bool fSync = false);
    size_t DynamicMemoryUsage() const;

    CDBIterator* NewIterator();
    bool IsEmpty();

    template <typename K>
    size_t EstimateSize(const K& key_begin, const K& key_end) const
    {
        DataStream ssKey1{}, ssKey2{};
        ssKey1.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey2.reserve(DBWRAPPER_PREALLOC_KEY_SIZE);
        ssKey1 << key_begin;
        ssKey2 << key_end;

        MDB_txn* txn{nullptr};
        int rc = mdb_txn_begin(m_env, nullptr, MDB_RDONLY, &txn);
        if (rc != MDB_SUCCESS) lmdb_handle_error(rc, "begin estimate transaction");

        MDB_cursor* cursor{nullptr};
        rc = mdb_cursor_open(txn, m_dbi, &cursor);
        if (rc != MDB_SUCCESS) {
            mdb_txn_abort(txn);
            lmdb_handle_error(rc, "open estimate cursor");
        }

        size_t estimate = 0;
        MDB_val first{ssKey1.size(), ssKey1.data()};
        MDB_val key = first;
        MDB_val value{};
        rc = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE);
        while (rc == MDB_SUCCESS) {
            if (memcmp(key.mv_data, ssKey2.data(), std::min(key.mv_size, ssKey2.size())) >= 0) break;
            estimate += key.mv_size + value.mv_size;
            rc = mdb_cursor_get(cursor, &key, &value, MDB_NEXT);
        }

        mdb_cursor_close(cursor);
        mdb_txn_abort(txn);
        if (rc != MDB_SUCCESS && rc != MDB_NOTFOUND) lmdb_handle_error(rc, "estimate size");
        return estimate;
    }
};

#endif // GLOBALBOOST_DBWRAPPER_H
