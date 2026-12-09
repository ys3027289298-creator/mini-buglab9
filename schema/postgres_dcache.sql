-- 目录项缓存的数据库目录缓存表（PostgreSQL 16）。
-- 服务端 server/dcache_db.py 在设置 DCACHE_DSN（psycopg2）时自动建表；
-- 本文件供手工初始化 / 评测方检查数据库结构使用。
--
-- 示例：
--   createdb dcache_lab
--   psql -d dcache_lab -f schema/postgres_dcache.sql
--   DCACHE_DSN="host=127.0.0.1 port=5432 dbname=dcache_lab user=postgres password=..." \
--     python3 -I server/dcache_server.py --port 18080 --cap 2048

CREATE TABLE IF NOT EXISTS dcache_entry (
    cache_key  TEXT PRIMARY KEY,          -- 目录项键（服务端文件路径）
    ino        BIGINT NOT NULL,           -- 路径解析出的 inode 号
    hit_count  BIGINT NOT NULL DEFAULT 0, -- 该条累计命中次数（前端按接口展示）
    lru_rank   INTEGER NOT NULL DEFAULT 0, -- 缓存快照序号，0 = 最近使用(MRU)
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS idx_dcache_entry_hits ON dcache_entry (hit_count DESC);
CREATE INDEX IF NOT EXISTS idx_dcache_entry_rank ON dcache_entry (lru_rank ASC);

-- 缓存实例元信息（容量、累计命中/淘汰、最近落库时间等）
CREATE TABLE IF NOT EXISTS dcache_meta (
    k TEXT PRIMARY KEY,
    v TEXT NOT NULL
);

-- 可选：命中流水（若需要审计每条命中的时间序列，而非仅累计计数）
CREATE TABLE IF NOT EXISTS dcache_hit_log (
    id         BIGSERIAL PRIMARY KEY,
    cache_key  TEXT NOT NULL,
    hit_at     TIMESTAMPTZ NOT NULL DEFAULT now(),
    source     TEXT NOT NULL DEFAULT 'lookup'
);
CREATE INDEX IF NOT EXISTS idx_dcache_hit_log_key_time ON dcache_hit_log (cache_key, hit_at DESC);
