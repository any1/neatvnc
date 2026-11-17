#pragma once

#include <stdint.h>
#include <stdbool.h>

struct hash_table {
	uint32_t size;
	uint8_t occupied[32];
	uint8_t lookup[256];
	uint32_t values[256];
};

static inline void hash_table_clear(struct hash_table* self)
{
	*self = (struct hash_table){};
}

// Fibonacci hashing: the constant here is 2^32 divided by the golden ratio.
static inline uint8_t hash_table_function(uint32_t value)
{
	return (value * 0x9e3779b9) >> 24;
}

static inline bool hash_table_index_is_occupied(const struct hash_table* self,
		uint8_t index)
{
	return self->occupied[index >> 3] & (1 << (index & 7));
}

static inline void hash_table_index_set_occupied(struct hash_table* self,
		uint8_t index)
{
	self->occupied[index >> 3] |= (1 << (index & 7));
}

static inline int hash_table_insert(struct hash_table* self, uint32_t value)
{
	if (self->size == 256)
		return -1;

	uint8_t index = hash_table_function(value);
	for (int c = 0; c < 256 && hash_table_index_is_occupied(self, index);
			++c, ++index) {
		uint8_t value_index = self->lookup[index];
		if (self->values[value_index] == value)
			return value_index;
	}

	hash_table_index_set_occupied(self, index);
	uint8_t value_index = self->size++;
	self->lookup[index] = value_index;
	self->values[value_index] = value;

	return value_index;
}

static inline int hash_table_find(const struct hash_table* self, uint32_t value)
{
	uint8_t index = hash_table_function(value);
	for (int c = 0; c < 256 && hash_table_index_is_occupied(self, index);
			++c, ++index) {
		uint8_t value_index = self->lookup[index];
		if (self->values[value_index] == value)
			return value_index;
	}
	return -1;
}
