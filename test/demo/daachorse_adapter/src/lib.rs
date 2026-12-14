//! Byte-oriented Daachorse baseline for the C demo benchmark.
//!
//! Workers keep a real overlapping stepper across chunks and preallocate all
//! reporting storage. Unique original IDs are reported per call, as for plain
//! rules in ms_scan_database/ms_scan_stream. No profile corpus is supplied.

use daachorse::bytewise::iter::FindOverlappingStepper;
use daachorse::{DoubleArrayAhoCorasick, DoubleArrayAhoCorasickBuilder, MatchKind};
use std::collections::HashMap;
use std::ffi::{c_char, c_int, c_void};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;
use std::sync::Arc;

const MS_SUCCESS: c_int = 0;
const MS_INVALID_PARA: c_int = -1;
const MS_MALLOC_FAIL: c_int = -2;
const MS_FIND_FAIL: c_int = -4;
const MAX_PATTERNS: u32 = (1 << 24) - 1;

struct Database {
    automaton: DoubleArrayAhoCorasick<u32>,
    original_ids: Vec<u32>,
}

struct DatabaseHandle(Arc<Database>);

struct Worker {
    // SAFETY: this reference points into the immutable Arc allocation in db.
    // Moving a Worker/Arc does not move that allocation. This field is declared
    // before db, so its lifetime ends before the final owning Arc can be freed.
    // The artificial 'static lifetime never escapes this private type or its
    // private scanning methods. The C API never exposes a stepper/reference.
    stepper: FindOverlappingStepper<'static, u32>,
    db: Arc<Database>,
    seen_epoch: Vec<u32>,
    epoch: u32,
    result_keys: Vec<u32>,
}

fn guarded(action: impl FnOnce() -> c_int) -> c_int {
    catch_unwind(AssertUnwindSafe(action)).unwrap_or(MS_INVALID_PARA)
}

fn zeroed_u32(count: usize) -> Result<Vec<u32>, c_int> {
    let mut values = Vec::new();
    values.try_reserve_exact(count).map_err(|_| MS_MALLOC_FAIL)?;
    values.resize(count, 0);
    Ok(values)
}

impl Worker {
    fn new(db: Arc<Database>) -> Result<Self, c_int> {
        let seen_epoch = zeroed_u32(db.original_ids.len())?;
        let mut result_keys = Vec::new();
        result_keys
            .try_reserve_exact(db.original_ids.len())
            .map_err(|_| MS_MALLOC_FAIL)?;
        // SAFETY: Arc keeps the immutable automaton at a stable address for
        // the complete Worker lifetime; see the field/drop invariant above.
        let automaton: &'static DoubleArrayAhoCorasick<u32> =
            unsafe { &(*Arc::as_ptr(&db)).automaton };
        let stepper = automaton.find_overlapping_stepper();
        Ok(Self {
            stepper,
            db,
            seen_epoch,
            epoch: 0,
            result_keys,
        })
    }

    fn reset_stream(&mut self) {
        self.stepper = self.automaton().find_overlapping_stepper();
    }

    fn automaton(&self) -> &'static DoubleArrayAhoCorasick<u32> {
        // Same stable-allocation invariant as in new(). Only private methods
        // use this reference, and each finishes before this Worker is freed.
        unsafe { &(*Arc::as_ptr(&self.db)).automaton }
    }

    fn begin_call(&mut self) {
        self.result_keys.clear();
        self.epoch = self.epoch.wrapping_add(1);
        if self.epoch == 0 {
            // Only once per 2^32 calls, never an O(rule_count) per-query reset.
            self.seen_epoch.fill(0);
            self.epoch = 1;
        }
    }

    fn record(&mut self, key: u32) {
        let index = key as usize;
        if self.seen_epoch[index] != self.epoch {
            self.seen_epoch[index] = self.epoch;
            // Capacity is the number of distinct IDs, so this never allocates.
            self.result_keys.push(key);
        }
    }

    unsafe fn report(&self, ids: *mut u32, count: *mut u32, capacity: u32) -> c_int {
        *count = self.result_keys.len() as u32;
        if self.result_keys.len() > capacity as usize {
            return MS_INVALID_PARA;
        }
        for (index, &key) in self.result_keys.iter().enumerate() {
            *ids.add(index) = self.db.original_ids[key as usize];
        }
        if self.result_keys.is_empty() {
            MS_FIND_FAIL
        } else {
            MS_SUCCESS
        }
    }

    unsafe fn scan(
        &mut self,
        data: &[u8],
        ids: *mut u32,
        count: *mut u32,
        capacity: u32,
        stream: bool,
    ) -> c_int {
        self.begin_call();
        if stream {
            // Staging the small public stepper makes capacity failures atomic.
            // The byte loop stays in Rust, with no per-byte C/Rust crossings.
            let mut candidate = self.stepper.clone();
            for &byte in data {
                candidate.consume(byte);
                for found in candidate.matches() {
                    self.record(found.value());
                }
            }
            let status = self.report(ids, count, capacity);
            if status == MS_SUCCESS || status == MS_FIND_FAIL {
                self.stepper = candidate;
            }
            status
        } else {
            // No Arc refcount updates or allocations in the per-query path.
            // The iterator includes every output, including suffix patterns.
            for found in self.automaton().find_overlapping_iter(data) {
                self.record(found.value());
            }
            self.report(ids, count, capacity)
        }
    }
}

/// The caller supplies valid, readable arrays and bytes for the stated lengths,
/// plus a writable database_out pointer. Handles are owned by this adapter.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_build(
    patterns: *const *const u8,
    lengths: *const u32,
    ids: *const u32,
    count: u32,
    use_prefilter: c_int,
    database_out: *mut *mut c_void,
) -> c_int {
    if database_out.is_null() {
        return MS_INVALID_PARA;
    }
    *database_out = ptr::null_mut();
    guarded(|| {
        if patterns.is_null()
            || lengths.is_null()
            || ids.is_null()
            || count == 0
            || count > MAX_PATTERNS
            || !(0..=1).contains(&use_prefilter)
        {
            return MS_INVALID_PARA;
        }
        let patterns = slice::from_raw_parts(patterns, count as usize);
        let lengths = slice::from_raw_parts(lengths, count as usize);
        let ids = slice::from_raw_parts(ids, count as usize);
        let mut original_ids = Vec::new();
        let mut id_keys = HashMap::new();
        let mut patvals = Vec::new();
        if original_ids.try_reserve_exact(count as usize).is_err()
            || id_keys.try_reserve(count as usize).is_err()
            || patvals.try_reserve_exact(count as usize).is_err()
        {
            return MS_MALLOC_FAIL;
        }
        for index in 0..count as usize {
            if patterns[index].is_null() || lengths[index] == 0 {
                return MS_INVALID_PARA;
            }
            let key = *id_keys.entry(ids[index]).or_insert_with(|| {
                let key = original_ids.len() as u32;
                original_ids.push(ids[index]);
                key
            });
            patvals.push((
                slice::from_raw_parts(patterns[index], lengths[index] as usize),
                key,
            ));
        }
        let automaton = match DoubleArrayAhoCorasickBuilder::new()
            .match_kind(MatchKind::Standard)
            .use_prefilter(use_prefilter != 0)
            .build_with_values(patvals)
        {
            Ok(automaton) => automaton,
            Err(_) => return MS_INVALID_PARA,
        };
        let handle = Box::new(DatabaseHandle(Arc::new(Database {
            automaton,
            original_ids,
        })));
        *database_out = Box::into_raw(handle).cast();
        MS_SUCCESS
    })
}

/// database must be a live database handle, worker_out writable.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_worker_create(
    database: *mut c_void,
    worker_out: *mut *mut c_void,
) -> c_int {
    if worker_out.is_null() {
        return MS_INVALID_PARA;
    }
    *worker_out = ptr::null_mut();
    guarded(|| {
        if database.is_null() {
            return MS_INVALID_PARA;
        }
        let db = &*(database.cast::<DatabaseHandle>());
        match Worker::new(Arc::clone(&db.0)) {
            Ok(worker) => {
                *worker_out = Box::into_raw(Box::new(worker)).cast();
                MS_SUCCESS
            }
            Err(status) => status,
        }
    })
}

unsafe fn scan_ffi(
    worker: *mut c_void,
    data: *const u8,
    length: u32,
    ids: *mut u32,
    id_count: *mut u32,
    capacity: u32,
    stream: bool,
) -> c_int {
    if id_count.is_null() {
        return MS_INVALID_PARA;
    }
    *id_count = 0;
    guarded(|| {
        if worker.is_null()
            || (data.is_null() && length != 0)
            || (ids.is_null() && capacity != 0)
        {
            return MS_INVALID_PARA;
        }
        let bytes = if length == 0 {
            &[]
        } else {
            slice::from_raw_parts(data, length as usize)
        };
        let worker = &mut *(worker.cast::<Worker>());
        worker.scan(bytes, ids, id_count, capacity, stream)
    })
}

/// See daachorse_adapter.h for pointer and reporting contracts.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_scan_block(
    worker: *mut c_void,
    data: *const u8,
    length: u32,
    ids: *mut u32,
    id_count: *mut u32,
    capacity: u32,
) -> c_int {
    scan_ffi(worker, data, length, ids, id_count, capacity, false)
}

/// worker must be live and exclusively used for this call.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_reset_stream(worker: *mut c_void) -> c_int {
    guarded(|| {
        if worker.is_null() {
            return MS_INVALID_PARA;
        }
        (&mut *(worker.cast::<Worker>())).reset_stream();
        MS_SUCCESS
    })
}

/// See daachorse_adapter.h for pointer and reporting contracts.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_scan_stream(
    worker: *mut c_void,
    data: *const u8,
    length: u32,
    ids: *mut u32,
    id_count: *mut u32,
    capacity: u32,
) -> c_int {
    scan_ffi(worker, data, length, ids, id_count, capacity, true)
}

/// Free a worker once; NULL is accepted.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_worker_free(worker: *mut c_void) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !worker.is_null() {
            drop(Box::from_raw(worker.cast::<Worker>()));
        }
    }));
}

/// Free a database handle once; workers retain their own ownership.
#[no_mangle]
pub unsafe extern "C" fn demo_daachorse_free(database: *mut c_void) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !database.is_null() {
            drop(Box::from_raw(database.cast::<DatabaseHandle>()));
        }
    }));
}

#[no_mangle]
pub extern "C" fn demo_daachorse_version() -> *const c_char {
    b"daachorse-5.1.0\0".as_ptr().cast()
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Fixture {
        db: *mut c_void,
        worker: *mut c_void,
    }

    impl Fixture {
        fn new(patterns: &[(&[u8], u32)], prefilter: bool) -> Self {
            let pointers: Vec<_> = patterns.iter().map(|(p, _)| p.as_ptr()).collect();
            let lengths: Vec<_> = patterns.iter().map(|(p, _)| p.len() as u32).collect();
            let ids: Vec<_> = patterns.iter().map(|(_, id)| *id).collect();
            let mut db = ptr::null_mut();
            let mut worker = ptr::null_mut();
            unsafe {
                assert_eq!(
                    demo_daachorse_build(
                        pointers.as_ptr(), lengths.as_ptr(), ids.as_ptr(),
                        patterns.len() as u32, if prefilter { 1 } else { 0 }, &mut db,
                    ),
                    MS_SUCCESS
                );
                assert_eq!(demo_daachorse_worker_create(db, &mut worker), MS_SUCCESS);
            }
            Self { db, worker }
        }

        fn scan(&mut self, data: &[u8], stream: bool) -> Vec<u32> {
            let mut ids = [0; 32];
            let mut count = 0;
            let status = unsafe {
                scan_ffi(self.worker, data.as_ptr(), data.len() as u32,
                         ids.as_mut_ptr(), &mut count, ids.len() as u32, stream)
            };
            assert_eq!(status, if count == 0 { MS_FIND_FAIL } else { MS_SUCCESS });
            let mut result = ids[..count as usize].to_vec();
            result.sort_unstable();
            result
        }
    }

    impl Drop for Fixture {
        fn drop(&mut self) {
            unsafe {
                demo_daachorse_worker_free(self.worker);
                demo_daachorse_free(self.db);
            }
        }
    }

    #[test]
    fn reports_overlaps_suffixes_and_original_ids() {
        for prefilter in [false, true] {
            let mut fixture = Fixture::new(
                &[(b"he", 9), (b"she", 800), (b"hers", u32::MAX), (b"a", 0), (b"aa", 7)],
                prefilter,
            );
            assert_eq!(fixture.scan(b"ushers aaa", false), [0, 7, 9, 800, u32::MAX]);
        }
    }

    #[test]
    fn deduplicates_occurrences_and_shared_ids_per_call() {
        let mut fixture = Fixture::new(&[(b"a", 45), (b"b", 45), (b"aa", 99)], false);
        assert_eq!(fixture.scan(b"aabaab", false), [45, 99]);
        assert_eq!(fixture.scan(b"aabaab", false), [45, 99]);
    }

    #[test]
    fn duplicate_patterns_preserve_distinct_original_ids() {
        let mut fixture = Fixture::new(&[(b"aba", 7), (b"aba", 200), (b"ba", 13)], false);
        assert_eq!(fixture.scan(b"ababa", false), [7, 13, 200]);
        assert_eq!(fixture.scan(b"ababa", true), [7, 13, 200]);
    }

    #[test]
    fn preserves_real_state_across_chunks_and_resets_between_queries() {
        let mut fixture = Fixture::new(&[(b"abcd", 100), (b"bcd", 11)], false);
        assert!(fixture.scan(b"ab", true).is_empty());
        assert!(fixture.scan(b"", true).is_empty());
        assert_eq!(fixture.scan(b"cd", true), [11, 100]);
        assert_eq!(unsafe { demo_daachorse_reset_stream(fixture.worker) }, MS_SUCCESS);
        assert!(fixture.scan(b"cd", true).is_empty());
        assert_eq!(fixture.scan(b"abcd", true), [11, 100]);
        // Plain IDs can be reported again when they occur in a later chunk.
        assert_eq!(fixture.scan(b"abcd", true), [11, 100]);
    }

    #[test]
    fn stream_capacity_failure_is_retryable_without_advancing_state() {
        let mut fixture = Fixture::new(&[(b"abcd", 40), (b"cd", 70)], false);
        assert!(fixture.scan(b"ab", true).is_empty());
        let mut count = 0;
        let mut sentinel = 1234;
        assert_eq!(unsafe {
            demo_daachorse_scan_stream(fixture.worker, b"cd".as_ptr(), 2,
                                      &mut sentinel, &mut count, 1)
        }, MS_INVALID_PARA);
        assert_eq!(count, 2);
        assert_eq!(sentinel, 1234);
        assert_eq!(fixture.scan(b"cd", true), [40, 70]);
    }

    #[test]
    fn binary_patterns_and_block_capacity_follow_the_c_contract() {
        let mut fixture = Fixture::new(&[(b"\0\xff", 90), (b"\xff", 1000)], false);
        let mut count = 999;
        assert_eq!(unsafe {
            demo_daachorse_scan_block(fixture.worker, b"\0\xff".as_ptr(), 2,
                                     ptr::null_mut(), &mut count, 0)
        }, MS_INVALID_PARA);
        assert_eq!(count, 2);
        assert_eq!(fixture.scan(b"\0\xff\0\xff", false), [90, 1000]);
        assert_eq!(unsafe {
            demo_daachorse_scan_block(fixture.worker, ptr::null(), 0,
                                     ptr::null_mut(), &mut count, 0)
        }, MS_FIND_FAIL);
        assert_eq!(count, 0);
    }

    #[test]
    fn workers_retain_the_database_and_do_not_share_stream_state() {
        let mut fixture = Fixture::new(&[(b"abc", 42)], false);
        let mut second = ptr::null_mut();
        unsafe {
            assert_eq!(demo_daachorse_worker_create(fixture.db, &mut second), MS_SUCCESS);
            demo_daachorse_free(fixture.db);
        }
        fixture.db = ptr::null_mut();
        assert!(fixture.scan(b"ab", true).is_empty());
        let first = fixture.worker;
        fixture.worker = second;
        assert!(fixture.scan(b"c", true).is_empty());
        fixture.worker = first;
        assert_eq!(fixture.scan(b"c", true), [42]);
        unsafe { demo_daachorse_worker_free(second) };
    }

    #[test]
    fn invalid_parameters_return_errors_and_do_not_leave_output_handles() {
        let mut db = 1usize as *mut c_void;
        assert_eq!(unsafe {
            demo_daachorse_build(ptr::null(), ptr::null(), ptr::null(), 0, 0, &mut db)
        }, MS_INVALID_PARA);
        assert!(db.is_null());
        let mut count = 99;
        assert_eq!(unsafe {
            demo_daachorse_scan_block(ptr::null_mut(), ptr::null(), 0,
                                     ptr::null_mut(), &mut count, 0)
        }, MS_INVALID_PARA);
        assert_eq!(count, 0);
        assert_eq!(unsafe { demo_daachorse_reset_stream(ptr::null_mut()) }, MS_INVALID_PARA);
    }
}
