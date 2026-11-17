#include "tst.h"
#include "hash-table.h"

static int test_hash_table_index_is_occupied(void)
{
	struct hash_table table = {
		.occupied = { 0, 1, 2 }
	};
	ASSERT_FALSE(hash_table_index_is_occupied(&table, 0));
	ASSERT_FALSE(hash_table_index_is_occupied(&table, 7));
	ASSERT_TRUE(hash_table_index_is_occupied(&table, 8));
	ASSERT_FALSE(hash_table_index_is_occupied(&table, 9));
	ASSERT_FALSE(hash_table_index_is_occupied(&table, 16));
	ASSERT_TRUE(hash_table_index_is_occupied(&table, 17));
	ASSERT_FALSE(hash_table_index_is_occupied(&table, 18));
	return 0;
}

static int test_hash_table_index_set_occupied(void)
{
	struct hash_table table = { };
	hash_table_index_set_occupied(&table, 8);
	hash_table_index_set_occupied(&table, 17);
	ASSERT_UINT_EQ(0, table.occupied[0]);
	ASSERT_UINT_EQ(1, table.occupied[1]);
	ASSERT_UINT_EQ(2, table.occupied[2]);
	return 0;
}

static int test_hash_table_insert_simple(void)
{
	struct hash_table table = {};
	ASSERT_INT_EQ(0, hash_table_insert(&table, 0x123456));
	ASSERT_UINT_EQ(0x123456, table.values[0]);
	ASSERT_UINT_EQ(1, table.size);
	return 0;
}

static int test_hash_table_insert_same_twice(void)
{
	struct hash_table table = {};
	ASSERT_INT_EQ(0, hash_table_insert(&table, 0x123456));
	ASSERT_INT_EQ(0, hash_table_insert(&table, 0x123456));
	ASSERT_UINT_EQ(0x123456, table.values[0]);
	ASSERT_UINT_EQ(1, table.size);
	return 0;
}

static int test_hash_table_fill(void)
{
	struct hash_table table = {};
	for (int i = 0; i < 256; ++i) {
		ASSERT_INT_EQ(i, hash_table_insert(&table, i));
	}
	ASSERT_INT_EQ(-1, hash_table_insert(&table, 256));
	ASSERT_INT_EQ(256, table.size);
	for (int i = 0; i < 256; ++i) {
		ASSERT_INT_EQ(i, hash_table_find(&table, i));
	}
	return 0;
}

static int test_hash_table_find_missing_in_full(void)
{
	struct hash_table table = {};
	for (int i = 0; i < 256; ++i)
		hash_table_insert(&table, i);
	ASSERT_INT_EQ(-1, hash_table_find(&table, 256));
	return 0;
}

int main()
{
	int r = 0;
	RUN_TEST(test_hash_table_index_is_occupied);
	RUN_TEST(test_hash_table_index_set_occupied);
	RUN_TEST(test_hash_table_insert_simple);
	RUN_TEST(test_hash_table_insert_same_twice);
	RUN_TEST(test_hash_table_fill);
	RUN_TEST(test_hash_table_find_missing_in_full);
	return r;
}
