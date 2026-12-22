// this file coordinates readers and writers in arrival order

#include "../definitions.h"
#include "clib_rwlock.h"
#include "../../third-party/rxi-log/log.h"

// local defines
#define LOCAL_DEFINE__CLIB_RWLOCK_SLOTS 64

// static function declarations
static uint64 *_clib_rwlock_internal__get_read_count(custom_rwlock_t *lock);
static void _clib_rwlock_internal__enqueue(custom_rwlock_t *lock, fifo_rwlock_node_t *node);
static void _clib_rwlock_internal__wait_for_turn(custom_rwlock_t *lock, fifo_rwlock_node_t *node);
static fifo_rwlock_node_t *_clib_rwlock_internal__dequeue(custom_rwlock_t *lock);

// file globals
static pthread_mutex_t g_slot_mutex = PTHREAD_MUTEX_INITIALIZER;
static boole g_slots[LOCAL_DEFINE__CLIB_RWLOCK_SLOTS] = { 0 };
static _Thread_local uint64 g_read_counts[LOCAL_DEFINE__CLIB_RWLOCK_SLOTS] = { 0 };

/**
 * @brief initializes a recursive lock and reserves its counter slot
 *
 * @param custom_rwlock_t* lock -> lock storage to initialize
 *
 * @attention initialization aborts if the counter slots are full or lock creation fails
 *
 * @return void
 */
void clib__rwlock_init(custom_rwlock_t *lock)
{
    uint64 slot = 0;

    // find a free slot
    pthread_mutex_lock(&g_slot_mutex);
    while (slot < LOCAL_DEFINE__CLIB_RWLOCK_SLOTS && g_slots[slot])
    {
        slot++;
    }

    // no free slot left
    if (slot == LOCAL_DEFINE__CLIB_RWLOCK_SLOTS)
    {
        pthread_mutex_unlock(&g_slot_mutex);
        abort();
    }

    // reserve the slot
    g_slots[slot] = TRUE;
    lock->read_count_slot = slot;
    pthread_mutex_unlock(&g_slot_mutex);

    // create mutex and conditions
    if (pthread_mutex_init(&lock->mutex, NULL_POINTER) != 0 || pthread_cond_init(&lock->upgrade_cv, NULL_POINTER) != 0)
    {
        abort();
    }

    // reset the lock state
    lock->next_ticket = 0;
    lock->serving_ticket = 0;
    lock->writer_thread = 0;
    lock->write_recursion = 0;
    lock->num_readers = 0;
    lock->queue_head = NULL_POINTER;
    lock->queue_tail = NULL_POINTER;
    lock->upgrade_pending = FALSE;
}

/**
 * @brief destroys an unused lock and releases its counter slot
 *
 * @param custom_rwlock_t* lock -> initialized lock with no holders or waiters
 *
 * @return void
 */
void clib__rwlock_destroy(custom_rwlock_t *lock)
{
    // all users have finished
    pthread_cond_destroy(&lock->upgrade_cv);
    pthread_mutex_destroy(&lock->mutex);

    // release the counter slot
    pthread_mutex_lock(&g_slot_mutex);
    g_slots[lock->read_count_slot] = FALSE;
    pthread_mutex_unlock(&g_slot_mutex);
}

/**
 * @brief acquires read access for the current thread
 *
 * @param custom_rwlock_t* lock -> initialized lock
 *
 * @attention the writer and existing readers may acquire the lock again
 *
 * @return void
 */
void clib__read_lock(custom_rwlock_t *lock)
{
    pthread_t self = 0;
    uint64 *my_read_count = NULL_POINTER;
    uint64 ticket = 0;
    fifo_rwlock_node_t waiter = { 0 };
    fifo_rwlock_node_t *node = NULL_POINTER;

    node = &waiter;

    // log the call
    DBG_RWLOCKS log_info("%s", "clib__read_lock ");

    // lock the mutex
    pthread_mutex_lock(&lock->mutex);
    self = pthread_self();

    // find the read counter
    my_read_count = _clib_rwlock_internal__get_read_count(lock);

    // track nested reads separately
    if (lock->write_recursion > 0 && pthread_equal(lock->writer_thread, self))
    {
        (*my_read_count)++;
        pthread_mutex_unlock(&lock->mutex);
        return;
    }

    // avoid queuing behind a writer waiting for this reader
    if (*my_read_count > 0)
    {
        (*my_read_count)++;
        lock->num_readers++;
        pthread_mutex_unlock(&lock->mutex);
        return;
    }

    // preserve arrival order
    ticket = lock->next_ticket++;

    // fill the queue node
    node->is_writer = FALSE;
    node->ticket = ticket;

    // add node to queue
    _clib_rwlock_internal__enqueue(lock, node);

    // wait for access
    _clib_rwlock_internal__wait_for_turn(lock, node);

    // count the new reader
    (*my_read_count)++;
    lock->num_readers++;

    // remove node, advance ticket
    _clib_rwlock_internal__dequeue(lock);
    lock->serving_ticket++;

    // admit adjacent readers
    if (lock->queue_head != NULL_POINTER && !lock->queue_head->is_writer)
    {
        pthread_cond_signal(&lock->queue_head->ready);
    }

    // unlock the mutex
    pthread_mutex_unlock(&lock->mutex);
}

/**
 * @brief acquires write access or upgrades a read lock
 *
 * @param custom_rwlock_t* lock -> initialized lock
 *
 * @attention a competing upgrade can release read access while waiting for write access
 *
 * @return void
 */
void clib__write_lock(custom_rwlock_t *lock)
{
    pthread_t self = 0;
    uint64 *my_read_count = NULL_POINTER;
    uint64 ticket = 0;
    fifo_rwlock_node_t waiter = { 0 };
    fifo_rwlock_node_t *node = NULL_POINTER;

    node = &waiter;

    // log the call
    DBG_RWLOCKS log_info("%s", "clib__write_lock ");

    // lock the mutex
    pthread_mutex_lock(&lock->mutex);
    self = pthread_self();

    // count recursive writes
    if (lock->write_recursion > 0 && pthread_equal(lock->writer_thread, self))
    {
        lock->write_recursion++;
        pthread_mutex_unlock(&lock->mutex);
        return;
    }

    // find the read counter
    my_read_count = _clib_rwlock_internal__get_read_count(lock);

    // upgrade read access
    if (*my_read_count > 0)
    {
        if (lock->upgrade_pending == FALSE)
        {
            // pause new readers
            lock->upgrade_pending = TRUE;

            // wait for other readers
            while (lock->num_readers > *my_read_count)
            {
                pthread_cond_wait(&lock->upgrade_cv, &lock->mutex);
            }

            // combine reads into one write lock
            lock->num_readers -= *my_read_count;
            *my_read_count = 0;
            lock->writer_thread = self;
            lock->write_recursion = 1;
            lock->upgrade_pending = FALSE;

            // unlock the mutex
            pthread_mutex_unlock(&lock->mutex);
            return;
        }
        else
        {
            // release reads so the first upgrade can finish
            lock->num_readers -= *my_read_count;
            *my_read_count = 0;

            // notify the upgrader
            pthread_cond_signal(&lock->upgrade_cv);
        }
    }

    // preserve arrival order
    ticket = lock->next_ticket++;

    // fill the queue node
    node->is_writer = TRUE;
    node->ticket = ticket;

    // add node to queue
    _clib_rwlock_internal__enqueue(lock, node);

    // wait for access
    _clib_rwlock_internal__wait_for_turn(lock, node);

    // store the new writer
    lock->writer_thread = self;
    lock->write_recursion = 1;

    // remove node, advance ticket
    _clib_rwlock_internal__dequeue(lock);
    lock->serving_ticket++;

    // unlock the mutex
    pthread_mutex_unlock(&lock->mutex);
}

/**
 * @brief releases one level of access for the current thread
 *
 * @param custom_rwlock_t* lock -> initialized lock
 *
 * @attention an upgraded write lock needs one unlock
 *
 * @return void
 */
void clib__unlock(custom_rwlock_t *lock)
{
    pthread_t self = 0;
    uint64 *my_read_count = NULL_POINTER;
    boole is_writer = FALSE;

    // lock the mutex
    pthread_mutex_lock(&lock->mutex);
    self = pthread_self();

    // find the read counter
    my_read_count = _clib_rwlock_internal__get_read_count(lock);

    // check for the writer
    is_writer = (lock->write_recursion > 0 && pthread_equal(lock->writer_thread, self));

    // release one lock level
    if (is_writer && *my_read_count > 0)
    {
        // A: release one writer-nested read
        DBG_RWLOCKS log_info("%s", "clib__unlock: nested-read under writer ");
        (*my_read_count)--;
    }
    else if (is_writer)
    {
        // B: release one write recursion level
        DBG_RWLOCKS log_info("%s", "clib__unlock: write ");
        lock->write_recursion--;
        if (lock->write_recursion == 0)
        {
            lock->writer_thread = 0;
        }
    }
    else if (*my_read_count > 0)
    {
        // C: release one read
        DBG_RWLOCKS log_info("%s", "clib__unlock: read ");
        (*my_read_count)--;
        lock->num_readers--;

        // if a thread is mid-upgrade, it wakes here to check whether it is
        // now the sole remaining reader
        if (lock->upgrade_pending != FALSE)
        {
            pthread_cond_signal(&lock->upgrade_cv);
        }
    }
    else
    {
        // called without holding this lock — log and ignore rather than
        // silently corrupting state
        DBG_RWLOCKS log_info("%s", "clib__unlock: WARNING called by thread that does not hold this lock");
        pthread_mutex_unlock(&lock->mutex);
        return;
    }

    // wake the next queued waiter when the lock is fully free
    if (lock->num_readers == 0 && lock->write_recursion == 0 && lock->queue_head)
    {
        pthread_cond_signal(&lock->queue_head->ready);
    }

    // unlock the mutex
    pthread_mutex_unlock(&lock->mutex);
}

/**
 * @brief finds this thread's recursive read count for a lock
 *
 * @param custom_rwlock_t* lock -> initialized lock
 *
 * @return uint64* -> pointer to the thread local counter
 */
static uint64 *_clib_rwlock_internal__get_read_count(custom_rwlock_t *lock)
{
    return &g_read_counts[lock->read_count_slot];
}

/**
 * @brief waits for the caller's turn without waking the entire queue
 *
 * @param custom_rwlock_t* lock -> lock protecting the queue
 * @param fifo_rwlock_node_t* node -> queue entry owned by this thread
 *
 * @attention the caller holds the mutex from insertion through removal
 *
 * @return void
 */
static void _clib_rwlock_internal__wait_for_turn(custom_rwlock_t *lock, fifo_rwlock_node_t *node)
{
    boole waiting = FALSE;

    // wait in ticket order
    while (node->ticket != lock->serving_ticket || lock->write_recursion > 0 || lock->upgrade_pending || (node->is_writer && lock->num_readers > 0))
    {
        // initialize before sleeping
        if (!waiting)
        {
            if (pthread_cond_init(&node->ready, NULL_POINTER) != 0)
            {
                abort();
            }
            waiting = TRUE;
        }
        pthread_cond_wait(&node->ready, &lock->mutex);
    }

    // release the condition
    if (waiting)
    {
        pthread_cond_destroy(&node->ready);
    }
}

/**
 * @brief appends a waiter while the lock mutex is held
 *
 * @param custom_rwlock_t* lock -> lock owning the queue
 * @param fifo_rwlock_node_t* node -> waiter that remains alive until dequeued
 *
 * @return void
 */
static void _clib_rwlock_internal__enqueue(custom_rwlock_t *lock, fifo_rwlock_node_t *node)
{
    // add node at end
    node->next = NULL_POINTER;
    if (lock->queue_tail == NULL_POINTER)
    {
        lock->queue_head = lock->queue_tail = node;
    }
    else
    {
        lock->queue_tail->next = node;
        lock->queue_tail = node;
    }
}

/**
 * @brief removes the first waiter while the lock mutex is held
 *
 * @param custom_rwlock_t* lock -> lock owning the queue
 *
 * @return fifo_rwlock_node_t* -> removed waiter or NULL_POINTER when empty
 */
static fifo_rwlock_node_t *_clib_rwlock_internal__dequeue(custom_rwlock_t *lock)
{
    fifo_rwlock_node_t *node = NULL_POINTER;

    // remove the first node
    node = lock->queue_head;
    if (node != NULL_POINTER)
    {
        lock->queue_head = node->next;
        if (lock->queue_head == NULL_POINTER)
        {
            lock->queue_tail = NULL_POINTER;
        }
    }
    return node;
}
