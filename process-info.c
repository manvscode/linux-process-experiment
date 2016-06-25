#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>



static inline bool file_exists( const char* path )
{
	return access( path, F_OK ) == 0;
}

static int readline( char *buffer, size_t size, FILE *stream )
{
    if( fgets( buffer, size, stream ) == NULL )
	{
        return EOF;
    }

    char *n = strchr( buffer, '\n' );

    if( n )
	{
        *n = '\0';
    }
	else
	{
        int c;
        while( (c = getchar()) != EOF && c != '\n');
        if( c == EOF )
		{
            return EOF;
        }
    }

    return 0;
}

typedef struct memory_range {
	uintptr_t start;
	uintptr_t end;
} memory_range_t;

typedef struct process_info {
	memory_range_t  heap;
	bool            heap_range_init;
	memory_range_t  stack;
	bool            stack_range_init;
	// we can have 0 or more thread local storage
	memory_range_t* thread_stack;
	size_t          thread_stack_size;
	size_t          thread_stack_count;
} process_info_t;


process_info_t* process_info_create( )
{
	process_info_t* process_info = malloc( sizeof(process_info_t) );

	if( process_info )
	{
		process_info->heap.start         = 0;
		process_info->heap.end           = 0;
		process_info->heap_range_init    = false;
		process_info->stack.start        = 0;
		process_info->stack.end          = 0;
		process_info->stack_range_init   = false;
		process_info->thread_stack       = NULL;
		process_info->thread_stack_size  = 0;
		process_info->thread_stack_count = 0;
	}

	return process_info;
}

static inline bool in_memory_range( memory_range_t range, const void* address )
{
	uintptr_t addr = (uintptr_t) address;
	return range.start <= addr && addr <= range.end;
}

void process_info_destroy( process_info_t* info )
{
	if( info )
	{
		if( info->thread_stack )
		{
			free( info->thread_stack );
		}

		free( info );
	}
}

static bool process_info_add_thread_stack( process_info_t* info, memory_range_t range )
{
	bool result = false;

	if( info->thread_stack_count >= info->thread_stack_size )
	{
		/*
		 * We need to grow our thread_stack array. We
		 * will be increasing it's size by 4
		 */
		size_t new_size = info->thread_stack_size + 4;
		void* result = realloc( info->thread_stack, new_size * sizeof(memory_range_t) );

		if( result )
		{
			info->thread_stack      = result;
			info->thread_stack_size = new_size;
		}
		else
		{
			goto done;
		}
	}

	info->thread_stack[ info->thread_stack_count++ ] = range;
	result = true;

done:
	return result;
}

bool process_info_gather( process_info_t* process_info )
{
	bool result = false;
	const char* maps_file = "/proc/self/maps";
	FILE* file = NULL;

	/*
	 * We are relying on /proc/self/maps to exist and have
	 * the expected format.  Some files in the proc file system
	 * will have slight differences between kernel versions.
	 */
	if( !file_exists(maps_file) )
	{
		LOGE( "maps file does not exist.\n" );
		goto done;
	}

	file = fopen( maps_file, "r" );

	if( file )
	{
		/*
		 * We are going to parse each line and look for lines
		 * that resemble stuff like this:
		 *
		 *   b6f62000-b6f6e000 r--s 00000000 00:0b 8199       /dev/__properties__
		 *   b6f6e000-b6fb3000 r-xp 00000000 b3:16 792        /system/lib/libc.so
		 *   b6fb3000-b6fb4000 ---p 00000000 00:00 0
		 *   b6fb4000-b6fb6000 r--p 00045000 b3:16 792        /system/lib/libc.so
		 *   b6fb6000-b6fb8000 rw-p 00047000 b3:16 792        /system/lib/libc.so
		 *   b6fb8000-b6fc6000 rw-p 00000000 00:00 0
		 *   b6fc7000-b6fc8000 r--p 00000000 00:00 0
		 *   b6fc8000-b6fd7000 r-xp 00000000 b3:16 240        /system/bin/linker
		 *   b6fd7000-b6fd8000 r--p 0000e000 b3:16 240        /system/bin/linker
		 *   b6fd8000-b6fd9000 rw-p 0000f000 b3:16 240        /system/bin/linker
		 *   b7002000-b7006000 rw-p 00000000 00:00 0
		 *   b74bc000-b74c7000 rw-p 00000000 00:00 0          [heap]
		 *   be978000-be999000 rw-p 00000000 00:00 0          [stack]
		 *   ffff0000-ffff1000 r-xp 00000000 00:00 0          [vectors]
		 *
		 * Each space-delimited line has 6 parts. We are only interested in
		 * the lines that pertain to the heap and stack. There could be multiple
		 * lines for the heap and/or stack. In addtion to the main process's [stack]
		 * there could be zero or more thread local storage. These will appear as
		 * [stack:<tid>] where <tid> is the thread id.
		 */
		char line[ 256 ] = { '\0' };
		while( !readline( line, sizeof(line), file ) )
		{
			//LOGI( "DEBUG Read line = %s", line );
			const char* parts[6] = { NULL };
			const char* delimiters = " ";
			int i = 0;

			for( const char* part = strtok( line, delimiters );
				 part;
				 part = strtok( NULL, delimiters ))
			{
				parts[ i ] = part;
				i += 1;
			}

			const char* mem_range = parts[ 0 ];
			const char* name      = parts[ 5 ];  // This could be missing.

			if( mem_range && name )
			{
				/*
				 * Now look for the lines that pertain to the heap
				 * and stack.
				 */
				if( strncmp(name, "[heap]", 6) == 0 ) // process heap
				{
					LOGI( "Found process heap at %s", mem_range );

					char* delimeter = strchr( mem_range, '-' );
					if( delimeter )
					{
						*delimeter = '\0';
						const char* start_of_heap_str = mem_range;
						const char* end_of_heap_str   = delimeter + 1;

						errno = 0;
						uintptr_t start = strtoull( start_of_heap_str, NULL, 16 );

						if( errno != 0 )
						{
							LOGE( "Converting from hex string to unsigned long long failed!" );
							goto done;
						}

						errno = 0;
						uintptr_t end = strtoull( end_of_heap_str, NULL, 16 );

						if( errno != 0 )
						{
							LOGE( "Converting from hex string to unsigned long long failed!" );
							goto done;
						}

						if( !process_info->heap_range_init )
						{
							process_info->heap.start       = start;
							process_info->heap.end         = end;
							process_info->heap_range_init  = true;
						}
						else
						{
							// Always keep the minimal start and the maximal end
							process_info->heap.start = process_info->heap.start < start ? process_info->heap.start : start;
							process_info->heap.end   = process_info->heap.end > end ? process_info->heap.end : end;
						}

						LOGI( "Process heap info updated (%x-%x).", process_info->heap.start, process_info->heap.end );
					}
					else
					{
						LOGE( "Memory range does not have the expected format!" );
						goto done;
					}
				}
				else if( strncmp(name, "[stack]", 7) == 0 ) // main process stack
				{
					LOGI( "Found process stack at %s", mem_range );

					char* delimeter = strchr( mem_range, '-' );
					if( delimeter )
					{
						*delimeter = '\0';
						const char* start_of_stack_str = mem_range;
						const char* end_of_stack_str   = delimeter + 1;

						errno = 0;
						uintptr_t start = strtoull( start_of_stack_str, NULL, 16 );

						if( errno != 0 )
						{
							LOGE( "Converting from hex string to unsigned long long failed!" );
							goto done;
						}

						errno = 0;
						uintptr_t end = strtoull( end_of_stack_str, NULL, 16 );

						if( errno != 0 )
						{
							LOGE( "Converting from hex string to unsigned long long failed!" );
							goto done;
						}

						if( !process_info->stack_range_init )
						{
							process_info->stack.start       = start;
							process_info->stack.end         = end;
							process_info->stack_range_init  = true;
						}
						else
						{
							// Always keep the minimal start and the maximal end
							process_info->stack.start = process_info->stack.start < start ? process_info->stack.start : start;
							process_info->stack.end   = process_info->stack.end > end ? process_info->stack.end : end;
						}

						LOGI( "Process stack info updated (%x-%x).", process_info->stack.start, process_info->stack.end );
					}
					else
					{
						LOGE( "Memory range does not have the expected format!" );
						goto done;
					}
				}
				else if( strncmp(name, "[stack:", 7) == 0 ) // thread's local stack
				{
					LOGI( "Found thread local stack at %s", mem_range );

					char* delimeter = strchr( mem_range, '-' );
					if( delimeter )
					{
						*delimeter = '\0';
						const char* start_of_stack_str = mem_range;
						const char* end_of_stack_str   = delimeter + 1;

						errno = 0;
						uintptr_t start = strtoull( start_of_stack_str, NULL, 16 );

						if( errno != 0 )
						{
							LOGE( "Converting from hex string to unsigned long long failed!" );
							goto done;
						}

						errno = 0;
						uintptr_t end = strtoull( end_of_stack_str, NULL, 16 );

						if( errno != 0 )
						{
							LOGE( "Converting from hex string to unsigned long long failed!" );
							goto done;
						}

						if( !process_info_add_thread_stack( process_info, (memory_range_t){ .start = start, .end = end } ) )
						{
							LOGE( "Failed to add information about thread stack!" );
							goto done;
						}
						else
						{
							LOGI( "Process thread stack info added." );
						}
					}
					else
					{
						LOGE( "Memory range does not have the expected format!" );
						goto done;
					}
				} // if
			}
			//else
			//{
			// LOGD( "Missing memory range and/or name parts on line!" );
			//} // if
		} // while

		result = true;
	}
	else
	{
		LOGE( "Unable to open maps file.\n" );
		result = false;
	}

	#if 0
	LOGI( "DEBUG        [heap] %x - %x", process_info->heap.start, process_info->heap.end );
	LOGI( "DEBUG       [stack] %x - %x", process_info->stack.start, process_info->stack.end );
	for( size_t i = 0; i < process_info->thread_stack_count; i++ )
	{
		LOGI( "DEBUG [stack:%05d] %x - %x", i, process_info->thread_stack[ i ].start, process_info->thread_stack[ i ].end );
	}
	#endif
	LOGI( "Finished gathering process info." );

done:
	if( file ) fclose( file );
	return result;
}
