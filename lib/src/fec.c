// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/fec.h>
#include <chiaki/thread.h>

#include <jerasure.h>
#include <cauchy.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>

#define FEC_MATRIX_CACHE_SIZE 16
#define FEC_STACK_MAX 512

typedef struct fec_matrix_cache_entry_t
{
	unsigned int k;
	unsigned int m;
	int *matrix;
} FecMatrixCacheEntry;

static FecMatrixCacheEntry fec_matrix_cache[FEC_MATRIX_CACHE_SIZE];
static size_t fec_matrix_cache_count = 0;

#if defined(_WIN32)
static SRWLOCK fec_matrix_cache_lock = SRWLOCK_INIT;
#define FEC_CACHE_LOCK() AcquireSRWLockExclusive(&fec_matrix_cache_lock)
#define FEC_CACHE_UNLOCK() ReleaseSRWLockExclusive(&fec_matrix_cache_lock)
#else
static pthread_mutex_t fec_matrix_cache_lock = PTHREAD_MUTEX_INITIALIZER;
#define FEC_CACHE_LOCK() pthread_mutex_lock(&fec_matrix_cache_lock)
#define FEC_CACHE_UNLOCK() pthread_mutex_unlock(&fec_matrix_cache_lock)
#endif

// jerasure never modifies the coding matrix (it builds and inverts a decoding
// copy), so cached matrices can be shared read-only. Entries are never evicted,
// so a matrix handed out here stays valid for the lifetime of the process.
static int *fec_get_matrix(unsigned int k, unsigned int m, bool *cached)
{
	FEC_CACHE_LOCK();
	for(size_t i=0; i<fec_matrix_cache_count; i++)
	{
		if(fec_matrix_cache[i].k == k && fec_matrix_cache[i].m == m)
		{
			*cached = true;
			int *matrix = fec_matrix_cache[i].matrix;
			FEC_CACHE_UNLOCK();
			return matrix;
		}
	}
	int *matrix = cauchy_original_coding_matrix(k, m, CHIAKI_FEC_WORDSIZE);
	if(matrix && fec_matrix_cache_count < FEC_MATRIX_CACHE_SIZE)
	{
		fec_matrix_cache[fec_matrix_cache_count].k = k;
		fec_matrix_cache[fec_matrix_cache_count].m = m;
		fec_matrix_cache[fec_matrix_cache_count].matrix = matrix;
		fec_matrix_cache_count++;
		*cached = true;
	}
	else
		*cached = false;
	FEC_CACHE_UNLOCK();
	return matrix;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_fec_decode(uint8_t *frame_buf, size_t unit_size, size_t stride, unsigned int k, unsigned int m, const unsigned int *erasures, size_t erasures_count)
{
	if(stride < unit_size)
		return CHIAKI_ERR_INVALID_DATA;
	bool cached;
	int *matrix = fec_get_matrix(k, m, &cached);
	if(!matrix)
		return CHIAKI_ERR_MEMORY;

	int jerasures_stack[FEC_STACK_MAX + 1];
	uint8_t *data_ptrs_stack[FEC_STACK_MAX];
	uint8_t *coding_ptrs_stack[FEC_STACK_MAX];
	int *jerasures = jerasures_stack;
	uint8_t **data_ptrs = data_ptrs_stack;
	uint8_t **coding_ptrs = coding_ptrs_stack;
	bool heap = false;
	if(k > FEC_STACK_MAX || m > FEC_STACK_MAX || erasures_count > FEC_STACK_MAX)
	{
		jerasures = calloc(erasures_count + 1, sizeof(int));
		data_ptrs = calloc(k, sizeof(uint8_t *));
		coding_ptrs = calloc(m, sizeof(uint8_t *));
		if(!jerasures || !data_ptrs || !coding_ptrs)
		{
			free(jerasures);
			free(data_ptrs);
			free(coding_ptrs);
			if(!cached)
				free(matrix);
			return CHIAKI_ERR_MEMORY;
		}
		heap = true;
	}
	memcpy(jerasures, erasures, erasures_count * sizeof(int));
	jerasures[erasures_count] = -1;

	for(size_t i=0; i<k+m; i++)
	{
		uint8_t *buf_ptr = frame_buf + stride * i;
		if(i < k)
			data_ptrs[i] = buf_ptr;
		else
			coding_ptrs[i - k] = buf_ptr;
	}

	int res = jerasure_matrix_decode(k, m, CHIAKI_FEC_WORDSIZE, matrix, 0, jerasures,
									 (char **)data_ptrs, (char **)coding_ptrs, unit_size);

	if(heap)
	{
		free(coding_ptrs);
		free(data_ptrs);
		free(jerasures);
	}
	if(!cached)
		free(matrix);
	return res < 0 ? CHIAKI_ERR_FEC_FAILED : CHIAKI_ERR_SUCCESS;
}

CHIAKI_EXPORT ChiakiErrorCode chiaki_fec_encode(uint8_t *frame_buf, size_t unit_size, size_t stride, unsigned int k, unsigned int m)
{
	if(stride < unit_size)
		return CHIAKI_ERR_INVALID_DATA;
	bool cached;
	int *matrix = fec_get_matrix(k, m, &cached);
	if(!matrix)
		return CHIAKI_ERR_MEMORY;

	uint8_t *data_ptrs_stack[FEC_STACK_MAX];
	uint8_t *coding_ptrs_stack[FEC_STACK_MAX];
	uint8_t **data_ptrs = data_ptrs_stack;
	uint8_t **coding_ptrs = coding_ptrs_stack;
	bool heap = false;
	if(k > FEC_STACK_MAX || m > FEC_STACK_MAX)
	{
		data_ptrs = calloc(k, sizeof(uint8_t *));
		coding_ptrs = calloc(m, sizeof(uint8_t *));
		if(!data_ptrs || !coding_ptrs)
		{
			free(data_ptrs);
			free(coding_ptrs);
			if(!cached)
				free(matrix);
			return CHIAKI_ERR_MEMORY;
		}
		heap = true;
	}

	for(size_t i=0; i<k; i++)
		data_ptrs[i] = frame_buf + stride * i;

	// write coding units directly to their destination (packed after the
	// source units, same layout as before)
	for(size_t i=0; i<m; i++)
		coding_ptrs[i] = frame_buf + k * unit_size + i * unit_size;

	jerasure_matrix_encode(k, m, CHIAKI_FEC_WORDSIZE, matrix,
							(char **)data_ptrs, (char **)coding_ptrs, unit_size);

	if(heap)
	{
		free(coding_ptrs);
		free(data_ptrs);
	}
	if(!cached)
		free(matrix);
	return CHIAKI_ERR_SUCCESS;
}
