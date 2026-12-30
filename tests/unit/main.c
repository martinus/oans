/*
 * The oans C unit suite: the runner, and nothing else.
 *
 * One translation unit per subject now, so this file holds only what must
 * exist exactly once - the MU_RUN_TEST list, main(), and the state minunit and
 * proptest keep. The two *_MAIN macros below are what pick this TU to own that
 * state; defining them anywhere else is a duplicate-symbol link error, and
 * defining them nowhere leaves the counters undefined at link time. Both loud,
 * which is the point: per-TU counters would give a suite that runs every test,
 * passes every assertion, and reports "0 tests" while exiting 0.
 *
 * The run order below is the order it has always been, and is deliberately not
 * grouped to match the file layout: every memdb() handle opens the same
 * shared-cache in-memory database, so several dbfile tests depend on running
 * before anything has stored a row.
 */
#include "suite.h"
#include "tsan.h"

/*
 * The state minunit and proptest declare `extern`, defined here because this is
 * the one file that exists exactly once. Their headers say why.
 */
int minunit_run = 0;
int minunit_assert = 0;
int minunit_fail = 0;
int minunit_status = 0;
double minunit_real_timer = 0;
double minunit_proc_timer = 0;
char minunit_last_message[MINUNIT_MESSAGE_LEN];
void (*minunit_setup)(void) = NULL;
void (*minunit_teardown)(void) = NULL;
uint64_t prop_seed_value;
bool prop_seed_resolved;
unsigned int prop_scale_value;
bool prop_scale_resolved;

char *exec_path;

/*
 * After every test: no filerec may still hold a ref. dedupe_phase_end() checks
 * the same (filerec_check_unreferenced()), but it aborts in whichever later
 * test ends a phase; this fails the test that leaked the ref, and names the
 * filerec (each test names its own).
 */
static void teardown_no_filerec_referenced(void)
{
	struct filerec *f;
	bool leaked = false;

	list_for_each_entry(f, &filerec_head, rec_list) {
		if (!f->refs)
			continue;
		if (!leaked) {
			minunit_fail++;
			printf("F\n");
		}
		leaked = true;
		printf("the test left filerec %s with %u refs\n",
		       f->filename, f->refs);
		f->refs = 0;	/* so the next test is not blamed too */
	}
	(void)fflush(stdout);
}

MU_TEST_SUITE(test_suite) {
	MU_SUITE_CONFIGURE(NULL, teardown_no_filerec_referenced);
	MU_RUN(test_running_checksum_repoints_the_secret_on_restore);
	MU_RUN(test_running_checksum_refuses_a_damaged_state);
	MU_RUN(test_running_checksum_save_refuses_a_short_buffer);
	MU_RUN(test_running_checksum_refuses_another_generation);
	MU_RUN(test_a_reused_running_checksum_saves_what_a_fresh_one_does);
	MU_RUN(test_digest_to_hex);
	MU_RUN(test_csum_path_values_are_the_format);
	MU_RUN(test_csum_path_clustered_takes_12_bits_from_the_directory_above);
	MU_RUN(test_is_block_zeroed);
	MU_RUN(test_is_area_ignored);
	MU_RUN(test_an_extent_digest_leaves_out_the_hole_before_it);
	MU_RUN(test_hole_read_before);
	MU_RUN(test_hash_core_takes_the_eof_extent_past_the_size);
	MU_RUN(test_hash_core_skips_whole_hole_blocks_and_reads_partial_ones);
	MU_RUN(test_hash_core_old_hole_digests_hash_the_read_hole_into_the_extent);
	MU_RUN(test_hash_core_starts_a_descriptor_on_the_block_grid);
	MU_RUN(test_hash_core_resumes_within_a_block);
	MU_RUN(test_hash_core_passes_within_a_long_run_of_zeroes);
	MU_RUN(test_hash_core_old_digests_describe_each_hole);
	MU_RUN(test_hash_core_keeps_a_96k_grid_across_a_preallocated_run);
	MU_RUN(test_hash_core_hashes_data_next_to_a_preallocated_extent);
	MU_RUN(test_hash_core_resumes_a_checkpoint_to_the_same_digests);
	MU_RUN(test_hash_core_hashes_empty_tiny_and_all_hole_files);
	MU_RUN(test_hash_core_hands_full_block_batches_to_the_sink);
	MU_RUN(test_hash_core_params_choose_the_rows);
	MU_RUN(test_hash_core_skip_zeroes_skips_a_partial_block);
	MU_RUN(test_hash_core_reports_stops_errors_and_a_short_file);
	MU_RUN(test_hash_core_inlined);
	MU_RUN(test_hash_core_reads_a_short_trailing_hole_with_the_last_block);
	MU_RUN(test_hash_core_gives_a_preallocated_partial_block_no_row);
	MU_RUN(test_hash_core_ends_a_preallocated_tail_at_eof);
	MU_RUN(test_hash_core_ends_a_trailing_hole_at_eof);
	MU_RUN(test_hash_core_hashes_the_data_of_an_inline_extent);
	MU_RUN(test_hash_core_empties_a_reused_row_for_a_preallocated_extent);
	MU_RUN(test_hash_core_skips_a_hole_of_exactly_one_block);
	MU_RUN(test_hash_core_digests_do_not_depend_on_the_layout);
	MU_RUN(test_hash_core_zero_runs_changed);
	MU_RUN(test_hash_core_carries_leftovers_into_the_next_read);
	MU_RUN(test_hash_core_sizes_the_staging_rows_from_the_mapped_blocks);
	MU_RUN(test_hash_core_saves_no_extent_state_between_extents);
	MU_RUN(test_block_len);
	MU_RUN(test_a_row_moves_when_its_name_is_stale);
	MU_RUN(test_two_swapped_files_each_get_a_row_of_their_own);
	MU_RUN(test_seen_inode);
	MU_RUN(test_seen_files);
	MU_RUN(test_seen_deduped_files_without_a_copy);
	MU_RUN(test_a_file_that_became_a_directory_is_skipped);
	MU_RUN(test_the_probe_skips_a_fifo_without_blocking);
	MU_RUN(test_a_walk_that_never_ran_is_freed_with_the_scan);
	MU_RUN(test_the_layout_copy_needs_extent_hashes);
	MU_RUN(test_the_scan_knows_when_it_began);
	MU_RUN(test_batched_rows_are_written_under_one_lock_and_queued_in_order);
	MU_RUN(test_a_full_row_batch_is_written_at_once);
	MU_RUN(test_a_batch_holding_a_big_file_is_written_at_once);
	MU_RUN(test_the_consumer_batches_new_rows_and_flushes_for_a_waiting_link);
	MU_RUN(test_a_failed_row_drops_only_its_own_file);
	MU_RUN(test_a_lost_batch_queues_none_of_its_rows);
	MU_RUN(test_a_hardlink_to_a_waiting_row_is_skipped);
	MU_RUN(test_waiting_rows_are_written_before_the_consumer_waits_on_the_walk);
	MU_RUN(test_the_last_rows_are_written_when_the_walk_ends);
	MU_RUN(test_the_listing_snapshot_is_refreshed_at_the_next_look_at_the_clock);
	MU_RUN(test_the_consumer_counts_each_regular_file_it_examines);
	MU_RUN(test_a_link_to_an_up_to_date_file_is_scanned_once);
	MU_RUN(test_a_row_hashed_with_a_hole_in_it_is_rehashed);
	MU_RUN(test_a_seeded_file_is_scanned_once);
	MU_RUN(test_a_row_lacking_a_needed_kind_is_not_up_to_date);
	MU_RUN(test_a_deduped_file_left_alone_is_hashed_again);
	MU_RUN(test_an_older_binarys_deduped_file_is_treated_as_this_ones);
	MU_RUN(test_a_lone_file_that_kept_its_extents_is_not_hashed);
	MU_RUN(test_an_older_row_is_looked_at_in_the_run_that_marks_it);
	MU_RUN(test_a_file_whose_copy_waits_to_be_hashed_is_left_alone);
	MU_RUN(test_an_only_whole_files_run_leaves_a_deduped_file_alone);
	MU_RUN(test_a_file_that_cannot_be_opened_keeps_its_hashes);
	MU_RUN(test_an_older_row_is_asked_for_its_hashes_once);
	MU_RUN(test_the_link_set_counts_an_inode_once_per_subvolume);
	MU_RUN(test_get_extent);
	MU_RUN(test_fiemap_has_hole);
	MU_RUN(test_fiemap_layout_key);
	MU_RUN(test_fiemap_layout_key_of_a_compressed_file_is_of_its_version);
	MU_RUN(test_fiemap_layout_digest_is_of_the_stored_records);
	MU_RUN(test_fiemap_maps_share);
	MU_RUN(test_fiemap_maps_share_by_address);
	MU_RUN(test_fiemap_maps_share_by_compressed_extent);
	MU_RUN(test_fiemap_range_poff_answers_for_the_whole_range);
	MU_RUN(test_fiemap_storage_cuts_records_to_the_range);
	MU_RUN(test_fiemap_storage_of_a_compressed_extent);
	MU_RUN(test_fiemap_data_covers_every_record_in_whole_blocks);
	MU_RUN(test_fiemap_inline_head);
	MU_RUN(test_fiemap_storage_measures_what_a_dedupe_frees);
	MU_RUN(test_sanitize_ctrl);
	MU_RUN(test_shell_quote);
	MU_RUN(test_path_at_or_below);
	MU_RUN(test_utf8_seq_len);
	MU_RUN(test_print_macros_take_an_else);
	MU_RUN(test_progress_copy_path);
	MU_RUN(test_ellipsize_path_stays_inside_the_path);
	MU_RUN(test_progress_json_dedupe_record_from_a_fixed_state);
	MU_RUN(test_progress_tty_dedupe_block_from_a_fixed_state);
	MU_RUN(test_progress_tty_worker_row_escapes_a_crafted_name);
	MU_RUN(test_progress_tty_32_slots_draw_a_header_and_8_rows);
	MU_RUN(test_progress_tty_rows_are_the_biggest_files);
	MU_RUN(test_progress_tty_few_slots_all_rows_sorted_under_the_header);
	MU_RUN(test_progress_tty_short_terminal_shrinks_the_rows_only);
	MU_RUN(test_progress_tty_no_slots_draw_no_thread_section);
	MU_RUN(test_progress_tty_every_line_erases_its_tail);
	MU_RUN(test_progress_tty_header_colors_on_and_off);
	MU_RUN(test_progress_tty_narrow_terminal_drops_header_fields_from_the_end);
	MU_RUN(test_progress_tty_a_long_path_row_fits_with_its_indent);
	MU_RUN(test_progress_tty_bar_line_drops_whole_fields_from_the_end);
	MU_RUN(test_progress_tty_dedupe_covers_the_pool_not_the_scan_slots);
	MU_RUN(test_progress_tty_header_shows_the_average_over_frames);
	MU_RUN(test_progress_tty_header_fields_keep_their_columns);
	MU_RUN(test_summary_ema_starts_at_the_counts_and_moves_63pct_in_tau);
	MU_RUN(test_summary_ema_irregular_frames_equal_the_same_time_in_one);
	MU_RUN(test_summary_ema_restarts_on_a_new_slot_count_and_a_reset);
	MU_RUN(test_summary_apportion_by_largest_remainder);
	MU_RUN(test_progress_json_scanning_record_from_a_fixed_state);
	MU_RUN(test_progress_json_hash_record_before_the_first_byte);
	MU_RUN(test_progress_json_scan_ends_with_its_settled_totals);
	MU_RUN(test_progress_json_done_record_carries_the_exit_status);
	MU_RUN(test_progress_path_two_stage_render);
	MU_RUN(test_storage_recommend_io_threads);
	MU_RUN(test_storage_recommend_hash_and_walk_threads_on_an_ssd);
	MU_RUN(test_storage_describe);
	MU_RUN(test_read_rotational_reads_what_sysfs_says);
	MU_RUN(test_prop_a_recommendation_is_never_zero_and_never_over_the_cap);
	MU_RUN(test_scan_bucket);
	MU_RUN(test_scan_workq_priority);
	MU_RUN(test_a_full_hash_batch_is_written_under_one_lock);
	MU_RUN(test_a_hash_batch_of_the_byte_cap_is_written_at_once);
	MU_RUN(test_a_worker_writes_its_batch_when_no_work_comes_within_its_wait);
	MU_RUN(test_work_that_comes_within_the_wait_keeps_the_batch);
	MU_RUN(test_a_drain_during_the_wait_writes_the_batch_at_once);
	MU_RUN(test_a_worker_writes_its_batch_when_it_exits);
	MU_RUN(test_an_interrupted_worker_writes_its_batch_before_dropping_the_queue);
	MU_RUN(test_the_batch_is_written_before_a_file_that_goes_alone);
	MU_RUN(test_a_failed_unit_in_a_hash_batch_keeps_the_others);
	MU_RUN(test_a_file_changed_while_hashed_is_no_donor);
	MU_RUN(test_a_file_changed_in_this_tick_is_no_donor);
	MU_RUN(test_donor_watch_needs_a_settled_file);
	MU_RUN(test_a_file_that_cannot_be_mapped_is_named_and_counted);
	MU_RUN(test_a_row_says_that_its_file_has_a_hole);
	MU_RUN(test_a_failed_checkpoint_keeps_its_rows_staged);
	MU_RUN(test_scan_hash_kinds_follow_the_parameters);
	MU_RUN(test_a_checkpoint_says_which_hashes_its_run_computed);
	MU_RUN(test_a_resume_needs_the_extents_before_it);
	MU_RUN(test_a_resume_drops_what_its_run_does_not_compute_or_is_none);
	MU_RUN(test_copies_are_written_with_the_batch_and_counted);
	MU_RUN(test_a_declined_copy_goes_back_to_its_worker);
	MU_RUN(test_copies_of_a_lost_batch_are_dropped);
	MU_RUN(test_an_interrupted_worker_writes_the_copies_it_holds);
	MU_RUN(test_a_file_whose_donor_is_gone_is_hashed_and_counted_once);
	MU_RUN(test_a_copy_declined_while_the_queue_is_empty_is_hashed_at_once);
	MU_RUN(test_a_file_changed_since_the_scan_began_takes_no_copy);
	MU_RUN(test_a_copys_row_has_the_flags_of_a_hashed_one);
	MU_RUN(test_only_the_declined_file_is_kept_from_a_copy);
	MU_RUN(test_a_small_file_is_keyed_only_if_all_its_extents_are_shared);
	MU_RUN(test_a_file_stopped_midway_credits_only_what_was_read);
	MU_RUN(test_starved_worker_line_reads_idle);
	MU_RUN(test_claim_for_points_the_slot_at_its_work);
	MU_RUN(test_printer_stop_ends_the_pause);
	MU_RUN(test_a_frame_wait_ends_at_the_next_frame);
	MU_RUN(test_scan_eta);
	MU_RUN(test_group_u64);
	MU_RUN(test_parse_size);
	MU_RUN(test_absolute_path);
	MU_RUN(test_human_size);
	MU_RUN(test_human_duration);
	MU_RUN(test_longpath);
	MU_RUN(test_prop_a_chunk_ends_on_a_boundary_and_is_the_longest_that_fits);
	MU_RUN(test_prop_the_chunk_walk_always_advances);
	MU_RUN(test_glob_basename);
	MU_RUN(test_glob_anchored_vs_any_depth);
	MU_RUN(test_glob_wildcards_respect_separators);
	MU_RUN(test_glob_double_star_without_a_separator);
	MU_RUN(test_glob_backslash_escapes);
	MU_RUN(test_glob_character_classes);
	MU_RUN(test_glob_a_class_is_one_name_character);
	MU_RUN(test_glob_a_name_that_is_not_utf8_is_matched);
	MU_RUN(test_glob_a_newline_in_a_name_is_just_a_character);
	MU_RUN(test_glob_directory_only);
	MU_RUN(test_glob_literal_paths_are_not_globs);
	MU_RUN(test_glob_reports_matching_pattern_and_counts);
	MU_RUN(test_glob_a_backslash_in_a_class_escapes);
	MU_RUN(test_glob_a_repeated_pattern_is_one_pattern);
	MU_RUN(test_glob_every_matching_pattern_counts);
	MU_RUN(test_glob_the_search_for_overlapping_patterns_ends);
	MU_RUN(test_glob_any_number_of_patterns_works);
	MU_RUN(test_glob_a_pattern_too_long_is_refused_by_name);
	MU_RUN(test_glob_a_star_component_is_never_empty);
	MU_RUN(test_glob_rejects_malformed);
	MU_RUN(test_glob_empty_set_matches_nothing);
	MU_RUN(test_prop_a_layout_matches_only_itself);
	MU_RUN(test_prop_a_split_record_is_not_the_layout_it_covers);
	MU_RUN(test_prop_stored_extents_come_back_where_they_were_put);
	MU_RUN(test_filerec_the_registry_finds_what_was_put_in_it);
	MU_RUN(test_filerec_is_unfindable_once_its_last_reference_goes);
	MU_RUN(test_prop_every_filerec_is_findable_by_its_own_id);
	MU_RUN(test_prop_the_hash_tree_counts_what_it_holds);
	MU_RUN(test_prop_removing_every_block_empties_the_hash_tree);
	MU_RUN(test_the_hash_tree_lists_its_files_in_block_order);
	MU_RUN(test_prop_a_files_blocks_walk_in_offset_order);
	MU_RUN(test_prop_a_dup_group_counts_its_own_members);
	MU_RUN(test_removing_an_extent_collapses_a_group_of_one);
	MU_RUN(test_a_group_is_keyed_on_digest_and_length_together);
	MU_RUN(test_insert_result_files_a_pair_under_one_length);
	MU_RUN(test_filerec_holds_one_descriptor_however_often_it_is_opened);
	MU_RUN(test_filerec_open_once_opens_each_file_exactly_once);
	MU_RUN(test_filerec_open_takes_only_the_file_that_was_scanned);
	MU_RUN(test_filerec_open_asks_for_noatime_and_falls_back);
	MU_RUN(test_prop_a_filerec_token_is_found_by_its_filerec);
	MU_RUN(test_whole_file_dupes_load_at_poff_zero);
	MU_RUN(test_the_whole_file_target_prefers_readonly_then_fewest_extents);
	MU_RUN(test_every_part_of_a_group_has_the_same_whole_file_target);
	MU_RUN(test_an_inlined_file_is_never_loaded_as_a_duplicate);
	MU_RUN(test_loading_one_filerec_treats_a_missing_id_as_success);
	MU_RUN(test_a_loaded_file_says_whether_its_hashes_are_worth_keeping);
	MU_RUN(test_block_hashes_load_into_the_tree_in_offset_order);
	MU_RUN(test_extent_hashes_load_as_groups_carrying_their_offsets);
	MU_RUN(test_block_groups_spanning_passes_load_with_their_older_member);
	MU_RUN(test_a_new_whole_file_target_takes_the_older_copies_with_it);
	MU_RUN(test_every_window_takes_the_same_extent_target);
	MU_RUN(test_a_file_with_kept_extents_is_in_no_extent_group);
	MU_RUN(test_extent_groups_spanning_passes_load_with_their_older_member);
	MU_RUN(test_dbfile_extent_rows_come_anchor_first_in_the_elected_order);
	MU_RUN(test_dbfile_block_rows_come_anchor_first_then_by_file);
	MU_RUN(test_dbfile_file_rows_come_target_first_then_by_id);
	MU_RUN(test_file_groups_a_new_file_reads_no_rows_of_its_old_group);
	MU_RUN(test_file_groups_every_way_loads_each_group_once);
	MU_RUN(test_file_groups_the_rest_of_a_pass);
	MU_RUN(test_file_groups_a_split_group_keeps_its_target);
	MU_RUN(test_file_groups_a_split_group_starts_over_without_its_target);
	MU_RUN(test_file_groups_the_older_members_follow_a_target_that_went);
	MU_RUN(test_file_groups_nothing_is_open_between_two_chunks);
	MU_RUN(test_file_groups_only_groups_with_work_cost_a_lookup);
	MU_RUN(test_file_groups_start_from_the_new_files_when_they_are_few);
	MU_RUN(test_file_groups_a_failed_query_fails_the_pass);
	MU_RUN(test_the_work_estimate_counts_only_groups_with_a_new_member);
	MU_RUN(test_the_first_scan_work_estimate_counts_every_group);
	MU_RUN(test_the_work_estimate_cuts_a_groups_work);
	MU_RUN(test_nondupe_extents_are_the_ones_nothing_else_shares);
	MU_RUN(test_nondupe_extents_grow_past_the_initial_capacity);
	MU_RUN(test_an_interrupted_load_publishes_nothing);
	MU_RUN(test_a_file_with_nothing_unique_yields_no_nondupe_extents);
	MU_RUN(test_nondupe_extents_ignore_whole_file_members);
	MU_RUN(test_a_mismatch_splits_the_run_rather_than_ending_the_search);
	MU_RUN(test_each_side_of_a_match_records_its_own_offsets);
	MU_RUN(test_a_run_stops_where_the_blocks_stop_being_contiguous);
	MU_RUN(test_prop_a_block_moves_once_and_onto_one_that_stays);
	MU_RUN(test_the_search_moves_only_blocks_inside_its_extents);
	MU_RUN(test_a_run_never_overlaps_its_source);
	MU_RUN(test_a_source_is_used_a_limited_number_of_times_per_area);
	MU_RUN(test_a_large_area_moves_onto_its_start);
	MU_RUN(test_how_much_of_an_area_stays);
	MU_RUN(test_the_start_of_a_large_area_is_a_source);
	MU_RUN(test_single_blocks_all_move_onto_the_first);
	MU_RUN(test_the_first_of_many_versions_is_the_source);
	MU_RUN(test_the_files_are_settled_in_the_order_of_their_blocks);
	MU_RUN(test_the_copies_looked_at_are_limited);
	MU_RUN(test_equal_runs_with_two_sources_are_two_groups);
	MU_RUN(test_a_short_final_block_shortens_the_recorded_run);
	MU_RUN(test_dedupe_driver_a_failed_search_is_a_failed_window);
	MU_RUN(test_dedupe_driver_the_search_opens_its_handles_behind_no_transaction);
	MU_RUN(test_dedupe_driver_no_search_behind_a_transaction_left_open);
	MU_RUN(test_dedupe_driver_a_report_with_a_failed_load_fails);
	MU_RUN(test_the_extent_search_driven_by_its_pool);
	MU_RUN(test_the_interrupt_flag_and_its_test_hooks);
	MU_RUN(test_a_worker_past_the_limit_waits_for_the_raise);
	MU_RUN(test_a_held_worker_waits_for_the_interrupt);
	MU_RUN(test_the_wind_down_notice_is_said_once);
	MU_RUN(test_fiemap_maps_a_real_file);
	MU_RUN(test_fiemap_map_never_claims_more_than_it_holds);
	MU_RUN(test_fiemap_map_outgrows_a_short_count);
	MU_RUN(test_fiemap_map_complete);
	MU_RUN(test_fiemap_a_failed_ioctl_fails_the_map);
	MU_RUN(test_fiemap_range_reports_an_error_but_not_a_hole);
	MU_RUN(test_fiemap_range_answers_for_the_range_asked_for);
	MU_RUN(test_fiemap_counts_nothing_shared_in_a_fresh_file);
	MU_RUN(test_a_refused_ioctl_is_an_error_not_a_zero_answer);
	MU_RUN(test_dedupe_classify_probe);

	/* The hashfile, against an in-memory SQLite - the same path a run
	 * without --hashfile takes, so none of this is a test-only seam. The
	 * golden-format test opens a private file instead, so it runs first
	 * here only to be read beside the format it pins. */
	MU_RUN(test_dbfile_the_place_of_an_unfinished_pass);
	MU_RUN(test_dbfile_an_upgrade_removes_the_place_of_a_pass);
	MU_RUN(test_dbfile_a_config_that_cannot_be_read_is_an_error);
	MU_RUN(test_dbfile_the_config_is_stored_all_or_nothing);
	MU_RUN(test_dbfile_the_format_matches_the_golden_file);
	MU_RUN(test_dbfile_identify_touches_only_what_is_ours);
	MU_RUN(test_dbfile_identify_knows_what_a_killed_first_run_left);
	MU_RUN(test_dbfile_a_creation_that_fails_anywhere_leaves_an_empty_file);
	MU_RUN(test_dbfile_a_rebuild_that_fails_anywhere_leaves_the_old_file);
	MU_RUN(test_dbfile_a_damage_check_that_fails_fails_the_open);
	MU_RUN(test_dbfile_a_rebuild_without_a_scan_config_stores_none);
	MU_RUN(test_dbfile_a_scan_rebuilds_a_damaged_hashfile);
	MU_RUN(test_dbfile_only_a_scans_open_rebuilds);
	MU_RUN(test_dbfile_a_rebuild_keeps_the_block_size_and_the_mode);
	MU_RUN(test_dbfile_a_file_another_run_rebuilt_meanwhile_stays);
	MU_RUN(test_dbfile_a_rebuild_names_an_unreadable_scan_config);
	MU_RUN(test_dbfile_an_open_that_cannot_write_says_so_once);
	MU_RUN(test_dbfile_has_scan_config_asks_without_writing);
	MU_RUN(test_dbfile_freed_pages_are_not_overwritten);
	MU_RUN(test_dbfile_a_hashfile_keeps_its_path_hash);
	MU_RUN(test_dbfile_an_upgrade_that_fails_anywhere_leaves_the_5_0_file);
	MU_RUN(test_dbfile_a_rebuilt_hashfile_has_the_newest_format);
	MU_RUN(test_dbfile_a_vacuum_needs_a_quarter_of_the_file_free);
	MU_RUN(test_dbfile_a_version_past_32_bits_is_another_version);
	MU_RUN(test_dbfile_a_short_config_value_is_not_overread);
	MU_RUN(test_dbfile_files_are_unique_on_the_inode_pair);
	MU_RUN(test_dbfile_max_dedupe_seq_tells_an_error_from_no_file);
	MU_RUN(test_dbfile_next_dedupe_seq_skips_empty_generations);
	MU_RUN(test_dbfile_a_failed_row_says_why);
	MU_RUN(test_dbfile_removing_a_file_takes_its_hashes);
	MU_RUN(test_dbfile_advancing_the_generation_keeps_hashes_and_checkpoint);
	MU_RUN(test_dbfile_pruning_unscanned_files_spares_checkpointed_ones);
	MU_RUN(test_dbfile_scan_config_round_trips_and_coerces_the_old_auto);
	MU_RUN(test_dbfile_a_failed_scan_config_load_is_an_error_not_a_config);
	MU_RUN(test_dbfile_run_history_totals_accumulate_but_skips_are_the_last_run);
	MU_RUN(test_dbfile_layout_matches_compares_every_record);
	MU_RUN(test_dbfile_update_extent_poff_is_for_the_whole_row);
	MU_RUN(test_dbfile_copying_a_donor_brings_all_three);
	MU_RUN(test_dbfile_a_stored_file_round_trips_every_field);
	MU_RUN(test_dbfile_stored_hash_kinds_go_by_the_rows);
	MU_RUN(test_dbfile_may_have_copy_asks_for_a_copy);
	MU_RUN(test_dbfile_removing_extent_hashes_clears_their_flag);
	MU_RUN(test_dbfile_dropping_block_hashes_clears_their_flag);
	MU_RUN(test_dbfile_a_row_event_changes_the_row_as_the_rules_say);
	MU_RUN(test_dbfile_the_sql_reads_the_flags_as_the_rules_do);
	MU_RUN(test_dbfile_a_lookup_runs_in_the_handles_lookaside);
	MU_RUN(test_a_refused_write_is_reported_rather_than_swallowed);
	MU_RUN(test_reads_still_answer_while_writes_are_refused);
	MU_RUN(test_dbfile_hashes_round_trip_their_offsets);
	MU_RUN(test_dbfile_load_checkpoint_declines_what_it_cannot_vouch_for);
	MU_RUN(test_dbfile_each_file_path_hands_every_row_in_table_order);
	MU_RUN(test_dbfile_removing_most_files_keeps_the_survivor_whole);
	MU_RUN(test_dbfile_a_rebuild_builds_no_index_the_hashfile_lacked);
	MU_RUN(test_dbfile_removing_exactly_half_rebuilds);
	MU_RUN(test_dbfile_removing_under_half_deletes_row_by_row);
	MU_RUN(test_dbfile_removing_a_few_files_deletes_them_with_their_hashes);
	MU_RUN(test_dbfile_prune_tables_are_every_child_of_files);
	/* The prune after a scan (prune.c), on the same in-memory hashfile;
	 * each closes its handle, so it leaves the file empty. */
	MU_RUN(test_prune_keeps_what_still_exists);
	MU_RUN(test_prune_only_enoent_and_enotdir_mean_gone);
	MU_RUN(test_prune_asks_no_stat_for_what_the_walk_saw);
	MU_RUN(test_prune_a_gone_tree_costs_a_stat_per_level_not_per_file);
	MU_RUN(test_prune_grows_past_its_initial_capacity);
	MU_RUN(test_prune_drops_what_the_scan_rejects);
	MU_RUN(test_scan_roots_a_path_is_left_out_by_where_it_lies);
	MU_RUN(test_scan_roots_without_recurse_a_deeper_path_is_not_judged);
	MU_RUN(test_scan_roots_the_root_directory_covers_everything);
	MU_RUN(test_scan_roots_the_walk_leaves_a_root_to_itself);
	MU_RUN(test_scan_roots_a_row_below_a_symlink_goes);
	MU_RUN(test_scan_roots_a_row_goes_by_what_is_at_its_path);
	MU_RUN(test_scan_roots_a_row_of_another_subvolume_goes);
	MU_RUN(test_scan_roots_a_row_in_a_skipped_subvolume_goes);
	MU_RUN(test_subvol_cache_asks_the_directory_of_an_unreadable_file);
	MU_RUN(test_prune_keeps_the_rows_of_a_root_that_is_away);
	MU_RUN(test_prune_a_root_that_is_away_keeps_what_the_scan_rejects);
	MU_RUN(test_prune_removes_a_deleted_root_that_was_a_file);
	/* The report modes' queries (dbfile_report.c). Each stores its own rows
	 * and closes its handle, so they come after every test that needs the
	 * file empty. */
	MU_RUN(test_dbfile_report_dup_summary_counts_what_the_dedupe_would_load);
	MU_RUN(test_dbfile_report_size_summary_reads_every_size);
	MU_RUN(test_dbfile_report_file_totals_past_an_int64);
	MU_RUN(test_dbfile_report_size_summary_reads_no_more_than_it_counted);
	MU_RUN(test_dbfile_report_identity_reads_the_header);
	MU_RUN(test_dbfile_report_recent_runs_lists_the_last_ones_newest_first);
	MU_RUN(test_dbfile_report_remove_file_checked_tells_none_from_one);
	/* The scan writer (dbfile_scan.c). Each holds a reader open across its
	 * writer and closes both, so it leaves the file empty too. */
	MU_RUN(test_scanw_a_unit_inside_a_unit_aborts);
	MU_RUN(test_scanw_a_failed_unit_keeps_the_batch);
	MU_RUN(test_scanw_autocommit_after_an_error_loses_the_batch);
	MU_RUN(test_scanw_the_fault_point_fails_the_nth_write);
	MU_RUN(test_scanw_a_commit_unit_commits_and_a_failed_commit_loses_the_batch);
	MU_RUN(test_scanw_a_unit_that_cannot_open_runs_nothing);
	MU_RUN(test_scanw_a_failed_release_loses_the_batch);
	MU_RUN(test_scanw_locked_can_decline_the_unit);
	MU_RUN(test_scanw_units_take_the_lock_once_and_keep_each_unit_alone);
	MU_RUN(test_scanw_units_write_nothing_once_the_batch_is_lost);
	MU_RUN(test_scanw_units_run_in_the_writers_lookaside);
	MU_RUN(test_scanw_timing_add_counts_sums_and_keeps_the_max);
	MU_RUN(test_scanw_stats_time_commits_and_checkpoints);
	MU_RUN(test_scanw_stats_each_hold_line_says_what_its_time_went_on);
	MU_RUN(test_scanw_stats_autocheckpoint_is_timed_inside_the_commit);
	MU_RUN(test_scanw_stats_autocheckpoint_from_the_threshold_on);
	MU_RUN(test_scanw_stats_a_slow_hold_says_what_held_the_lock);
	/* The rules for the flags of a file's row. */
	MU_RUN(test_row_state_each_event_changes_these_bits);
	MU_RUN(test_row_state_events_leave_the_scans_findings);
	MU_RUN(test_row_state_no_event_keeps_rows_the_file_has_not);
	MU_RUN(test_row_state_a_deduped_file_waits_for_its_copies_to_go);
	MU_RUN(test_row_state_a_file_is_hashed_for_a_kind_it_lacks);
	MU_RUN(test_row_state_a_refusal_or_a_hole_costs_no_hashing);
	MU_RUN(test_row_state_a_snapshot_keeps_no_extent_rows);
	/* The scan's helpers: the 128-bit key set behind the seen-inode set
	 * and the donor table, the --exclude set, the skip counters. */
	MU_RUN(test_range_set_counts_each_position_once);
	MU_RUN(test_prop_range_set_is_a_set_of_positions);
	MU_RUN(test_range_set_fills_its_leaves);
	MU_RUN(test_u128set_finds_what_was_added_and_nothing_else);
	MU_RUN(test_u128set_an_uninitialised_set_holds_nothing);
	MU_RUN(test_u128set_keeps_the_first_value);
	MU_RUN(test_u128set_survives_growing_with_colliding_keys);
	MU_RUN(test_priority_lower_is_nice_19_and_idle_io);
	MU_RUN(test_priority_describe);
	MU_RUN(test_priority_io_class_names);
	MU_RUN(test_exclude_nothing_is_excluded_without_patterns);
	MU_RUN(test_exclude_matches_the_added_patterns);
	MU_RUN(test_exclude_messages_escape_the_pattern);
	MU_RUN(test_scan_stats_an_errno_lands_in_its_bucket);
	MU_RUN(test_scan_stats_every_bucket_is_named_and_classed);
	MU_RUN(test_scan_stats_the_eta_calibration_sums_per_file);
	MU_RUN(test_scan_stats_the_totals_count_examined_and_hashed_files);
	/* The filesystem lock: each test resets it before and after. */
	MU_RUN(test_fs_lock_the_first_root_locks_its_filesystem);
	MU_RUN(test_fs_lock_off_btrfs_the_device_decides);
	MU_RUN(test_fs_lock_a_btrfs_subvolume_is_verified_by_uuid_once);
	MU_RUN(test_fs_lock_a_btrfs_root_on_another_filesystem_is_refused);
	MU_RUN(test_fs_lock_the_hashfile_uuid_pins_the_filesystem);
	MU_RUN(test_fs_lock_a_root_that_cannot_be_probed_locks_nothing);
	MU_RUN(test_fs_lock_none_usable_needs_a_root_that_failed);
	MU_RUN(test_fs_lock_a_files_answer_settles_the_filesystem);
	MU_RUN(test_fs_lock_inconclusive_answers_stop_at_the_cap);
	MU_RUN(test_fs_lock_unaskable_files_stop_at_their_own_cap);
	MU_RUN(test_fs_lock_an_unsettled_filesystem_is_reported_by_what_was_tried);
	MU_RUN(test_fs_lock_a_walker_never_counts_a_root);
	MU_RUN(test_fs_lock_only_btrfs_and_xfs_are_known_by_name);
	MU_RUN(test_walk_lists_every_file_once);
	MU_RUN(test_walk_without_recurse_lists_only_the_root);
	MU_RUN(test_walk_does_not_follow_a_directory_that_became_a_link);
	MU_RUN(test_walk_of_nothing_ends);
	MU_RUN(test_walk_hands_files_over_in_order);
	MU_RUN(test_walk_queues_files_in_chains);
	MU_RUN(test_walk_the_consumer_takes_everything_queued_at_once);
	MU_RUN(test_walk_hands_over_directories_across_block_boundaries);
	MU_RUN(test_walk_hands_over_a_path_longer_than_path_max);
	MU_RUN(test_walk_a_far_mtime_is_kept_apart);
	MU_RUN(test_walk_abort_stops_the_walkers);
	MU_RUN(test_walk_interrupt_stops_the_walkers);
	MU_RUN(test_walk_the_callers_stop_stops_the_walkers);
	MU_RUN(test_walk_a_timed_wait_is_not_the_end);
	MU_RUN(test_walk_a_pop_without_waiting_takes_every_file_and_the_end);
	MU_RUN(test_walk_after_an_aborted_walk_lists_everything);
	MU_RUN(test_dedupe_report_quiet_lines);
	MU_RUN(test_dedupe_report_a_run_that_changed_nothing_prints_zeros);
	MU_RUN(test_dedupe_report_rows_take_their_own_figures_right_aligned);
	MU_RUN(test_dedupe_report_not_deduped_and_already_shared_are_rows);
	MU_RUN(test_dedupe_report_net_change_line_follows_the_table);
	MU_RUN(test_dedupe_report_colours_only_labels_reclaimed_and_the_hint);
	MU_RUN(test_dedupe_report_lone_groups_under_verbose);
	MU_RUN(test_dedupe_phase_begin_resets_the_counts);
	MU_RUN(test_dedupe_phase_counts_a_lone_member_and_reaps_in_order);
	MU_RUN(test_dedupe_phase_begin_unfreezes_the_watermark);

	/* Property-based (src/proptest.h). Grouped rather than interleaved: they
	 * are a different question about the same code, and a failure here names
	 * a seed to replay rather than a case to read. */
	MU_RUN(test_prop_sanitize_ctrl_leaves_nothing_dangerous);
	MU_RUN(test_prop_sanitize_ctrl_truncates_on_whole_escapes);
	MU_RUN(test_prop_sanitize_ctrl_is_identity_on_ordinary_names);
	MU_RUN(test_prop_checksum_resumes_at_any_split);
	MU_RUN(test_prop_checksum_refuses_any_damaged_header);
	MU_RUN(test_prop_maps_share_exactly_when_every_block_does);
	MU_RUN(test_prop_ranges_of_one_address_share);
	MU_RUN(test_prop_maps_share_with_themselves);
	MU_RUN(test_prop_maps_never_share_without_a_real_address);
	MU_RUN(test_prop_what_a_dedupe_frees_is_what_only_the_destination_is_on);
	MU_RUN(test_prop_fiemap_data_is_all_but_the_holes);
	MU_RUN(test_prop_a_bare_pattern_reads_only_the_basename);
	MU_RUN(test_prop_adding_a_pattern_never_unexcludes_a_path);
	MU_RUN(test_prop_a_directory_pattern_never_matches_a_file);
	MU_RUN(test_prop_a_literal_path_matches_itself_and_nothing_else);
	MU_RUN(test_prop_parse_size_scales_by_the_suffix);
	MU_RUN(test_prop_human_size_picks_a_real_unit);
	MU_RUN(test_prop_human_duration_reads_back);
	MU_RUN(test_prop_num_digits_matches_printf);
	MU_RUN(test_prop_group_u64_truncates_to_a_prefix);
	MU_RUN(test_prop_summary_apportion_sums_to_n_by_largest_remainder);

	/* The dedupe workers against an in-memory filesystem (dedupe_io.h). */
	MU_RUN(test_a_thread_starts_with_a_small_stack);
	MU_RUN(test_dedupe_io_splits_a_large_group_by_destinations);
	MU_RUN(test_dedupe_io_splits_a_long_extent_into_32m_rounds);
	MU_RUN(test_dedupe_io_closes_the_target_when_the_last_member_is_skipped);
	MU_RUN(test_dedupe_io_counts_members_a_target_reopen_failure_drops);
	MU_RUN(test_dedupe_io_goes_on_when_the_target_is_replaced);
	MU_RUN(test_dedupe_io_elects_among_the_rest_without_a_copy_of_the_target);
	MU_RUN(test_dedupe_io_replaces_a_later_target_by_one_of_its_kind);
	MU_RUN(test_dedupe_io_counts_a_member_that_cannot_be_opened);
	MU_RUN(test_dedupe_io_keeps_earlier_rounds_of_a_destination_failing_later);
	MU_RUN(test_dedupe_io_reports_earlier_rounds_when_the_ioctl_fails);
	MU_RUN(test_dedupe_io_does_not_retry_einval_on_whole_blocks);
	MU_RUN(test_dedupe_io_takes_a_shortened_request_as_done);
	MU_RUN(test_dedupe_io_asks_each_fake_for_its_block_size);
	MU_RUN(test_dedupe_io_counts_each_way_a_destination_is_left_alone);
	MU_RUN(test_dedupe_io_culls_against_the_target_not_pairwise);
	MU_RUN(test_dedupe_push_reads_no_group_after_pushing_it);
	MU_RUN(test_dedupe_io_elects_the_first_usable_member_as_target);
	MU_RUN(test_plan_cull_by_poff_drops_only_what_shares_the_target);
	MU_RUN(test_cull_by_poff_removes_what_it_drops);
	MU_RUN(test_plan_member_decides_each_fate);
	MU_RUN(test_plan_member_holds_a_last_block_to_the_scanned_size);
	MU_RUN(test_plan_member_lists_the_storage_of_each_destination);
	MU_RUN(test_fill_batch_takes_one_call_of_destinations);
	MU_RUN(test_fill_batch_keeps_nothing_of_a_refused_member);
	MU_RUN(test_dedupe_round_next_splits_a_request_by_length);
	MU_RUN(test_dedupe_round_next_asks_one_call_of_destinations);
	MU_RUN(test_dedupe_round_next_retries_einval_in_whole_blocks);
	MU_RUN(test_dedupe_round_next_continues_each_destination_where_it_stands);
	MU_RUN(test_dedupe_round_next_ends_each_destination_on_its_own);
	MU_RUN(test_dedupe_io_finishes_a_destination_shared_piecemeal);
	MU_RUN(test_dedupe_io_skips_a_member_that_is_another_file);
	MU_RUN(test_dedupe_io_dedupes_refused_members_among_themselves);
	MU_RUN(test_dedupe_io_retries_whole_blocks_before_another_target);
	MU_RUN(test_dedupe_io_leaves_a_target_that_cannot_dedupe);
	MU_RUN(test_dedupe_io_counts_a_refused_member_left_alone_once);
	MU_RUN(test_dedupe_io_gives_up_on_a_group_that_refuses_every_pair);
	MU_RUN(test_dedupe_io_batches_the_refused_members_too);
	MU_RUN(test_dedupe_io_reports_the_files_to_try_again);
	MU_RUN(test_dedupe_io_tries_no_other_target_after_a_partial_dedupe);
	MU_RUN(test_dedupe_io_reads_nothing_of_a_member_refused_again);
	MU_RUN(test_dedupe_io_forgives_a_member_the_kernel_takes_again);
	MU_RUN(test_dedupe_io_does_not_forgive_a_member_another_target_took);
	MU_RUN(test_dedupe_io_reports_the_hole_a_target_gives);
	MU_RUN(test_dedupe_io_reports_the_holes_a_target_fills);
	MU_RUN(test_dedupe_io_reports_no_hole_it_does_not_know_of);
	MU_RUN(test_dedupe_io_tells_two_extents_of_one_refused_file_apart);
	MU_RUN(test_dedupe_io_culls_members_on_the_targets_extent_unopened);
	MU_RUN(test_dedupe_io_does_not_prefetch_a_retry_again);
	MU_RUN(test_plan_member_queues_every_member_when_the_target_cannot_be_mapped);
	MU_RUN(test_dedupe_io_counts_no_storage_the_target_is_on);
	MU_RUN(test_dedupe_io_counts_nothing_freed_for_an_unmapped_destination);
	MU_RUN(test_dedupe_io_counts_storage_once_across_groups);
	MU_RUN(test_dedupe_io_takes_back_storage_a_later_target_is_on);
	MU_RUN(test_dedupe_io_counts_no_storage_a_failed_destination_is_on);
	MU_RUN(test_dedupe_io_takes_back_storage_a_failed_member_kept);
	MU_RUN(test_account_freed_follows_files_another_batch_moved);
	MU_RUN(test_dedupe_io_counts_no_tail_a_shrunk_target_lost);
	MU_RUN(test_dedupe_io_drops_a_file_that_changed_within_its_last_block);
	MU_RUN(test_dedupe_io_does_not_retry_what_the_next_run_cannot_change);
	MU_RUN(test_dedupe_io_asks_nothing_past_the_end_of_a_shrunk_target);
	MU_RUN(test_dedupe_io_passes_over_a_hole_of_all_files);
	MU_RUN(test_dedupe_io_asks_about_a_hole_the_target_has_data_for);
	MU_RUN(test_dedupe_io_finds_holes_and_storage_inside_the_files);
	MU_RUN(test_dedupe_io_dedupes_zeros_against_an_all_hole_target);
	MU_RUN(test_dedupe_io_leaves_out_the_targets_inline_data);
	MU_RUN(test_dedupe_io_takes_the_first_block_off_a_longer_extent);
	MU_RUN(test_dedupe_io_dedupes_inline_data_of_a_destination);
	MU_RUN(test_dedupe_io_leaves_inline_data_of_a_copy_that_shares_the_rest);
	MU_RUN(test_dedupe_io_dedupes_a_tail_behind_inline_data);
	MU_RUN(test_dedupe_io_asks_a_refused_member_behind_inline_data);
	MU_RUN(test_piece_within_cuts_a_piece_to_a_part);
	MU_RUN(test_dedupe_io_finds_the_holes_of_each_batch);
	MU_RUN(test_dedupe_io_ends_a_batch_of_fragmented_files_early);
	MU_RUN(test_dedupe_round_next_passes_over_holes);
	MU_RUN(test_dedupe_round_next_starts_past_a_shrunk_source);
	MU_RUN(test_dedupe_round_next_takes_short_holes_along);
	MU_RUN(test_a_groups_work_has_a_limit);
	MU_RUN(test_dedupe_io_reports_each_skip_under_verbose);
	MU_RUN(test_dedupe_io_debug_output_escapes_names);
	MU_RUN(test_dedupe_io_debug_output_names_the_files_of_the_call);
	MU_RUN(test_dedupe_sink_drops_every_whole_file_members_hashes);
	MU_RUN(test_dedupe_sink_is_told_whose_hashes_may_stay);
	MU_RUN(test_dedupe_sink_keeps_no_hashes_of_a_stand_in_target);
	MU_RUN(test_dedupe_sink_stores_the_rescanned_poff_of_each_extent_member);
	MU_RUN(test_dedupe_io_finishes_an_extent_that_failed_half_way);
	MU_RUN(test_dedupe_sink_forgets_a_member_that_is_gone);
	MU_RUN(test_dedupe_sink_tries_a_kept_gone_member_again);
	MU_RUN(test_dedupe_sink_is_flushed_before_the_watermark_moves);
	MU_RUN(test_dedupe_sink_hashfile_writes_the_rows_and_commits_them_at_flush);
	MU_RUN(test_dedupe_sink_hashfile_keeps_a_gone_member_of_a_root_that_is_away);
	MU_RUN(test_dedupe_sink_hashfile_commits_every_max_groups_and_at_flush);
	MU_RUN(test_dedupe_sink_hashfile_begins_again_after_a_rolled_back_transaction);
	MU_RUN(test_dedupe_sink_hashfile_writes_the_members_sorted_and_in_parts);
	MU_RUN(test_dedupe_sink_hashfile_ends_a_part_by_its_age);
	MU_RUN(test_dedupe_sink_hashfile_undoes_a_part_that_fails);
	MU_RUN(test_dedupe_sink_hashfile_keeps_two_sets_of_rows_per_group);
	MU_RUN(test_dedupe_sink_hashfile_counts_no_set_without_rows);
	MU_RUN(test_dedupe_sink_hashfile_drops_before_it_keeps_one);
	MU_RUN(test_dedupe_sink_hashfile_keeps_no_stale_rows);
	MU_RUN(test_dedupe_sink_hashfile_commits_a_transaction_no_group_comes_to);
	MU_RUN(test_dedupe_sink_hashfile_records_every_failed_write);
	MU_RUN(test_dedupe_sink_hashfile_writes_the_holes_at_the_end);
	MU_RUN(test_dedupe_sink_hashfile_records_holes_it_could_not_write);
	MU_RUN(test_dedupe_sink_reports_each_members_own_offsets);
	MU_RUN(test_a_results_tree_changes_only_under_its_own_lock);
	MU_RUN(test_results_tree_inserts_and_removes_run_concurrently);
	MU_RUN(test_model_mem_stats_prints_every_type_in_order);
	MU_RUN(test_ownership_the_registry_aborts_on_another_thread);
	MU_RUN(test_ownership_a_filerec_still_in_a_hash_tree_is_not_freed);
	MU_RUN(test_ownership_freed_model_objects_read_as_poison);
	MU_RUN(test_ownership_the_producer_reads_no_group_it_pushed);
	MU_RUN(test_ownership_nothing_inserts_into_a_pushed_group);
	MU_RUN(test_ownership_a_worker_runs_only_a_group_pushed_to_it);
	MU_RUN(test_ownership_the_producer_loads_one_batch_at_a_time);
	MU_RUN(test_ownership_a_batch_is_sealed_once);
	MU_RUN(test_ownership_a_batch_is_reaped_only_after_its_seal);
	MU_RUN(test_ownership_no_batch_is_reaped_while_one_loads);
	MU_RUN(test_ownership_no_drain_while_a_batch_loads);
	MU_RUN(test_ownership_no_filerec_is_referenced_at_the_phase_end);
	MU_RUN(test_dedupe_push_reaps_no_batch_while_one_loads);
	MU_RUN(test_cli_defaults);
	MU_RUN(test_cli_each_option_sets_its_field);
	MU_RUN(test_cli_short_forms_and_verbosity);
	MU_RUN(test_cli_no_skip_readonly_subvols_undoes_the_skip);
	MU_RUN(test_cli_dedupe_options);
	MU_RUN(test_cli_thread_counts);
	MU_RUN(test_cli_size_options);
	MU_RUN(test_cli_blocksize);
	MU_RUN(test_cli_progress_takes_only_json);
	MU_RUN(test_cli_priority_takes_low_or_normal);
	MU_RUN(test_cli_a_bad_exclude_stops_the_run);
	MU_RUN(test_cli_the_hashfile_and_its_sidecars_are_excluded);
	MU_RUN(test_cli_report_modes);
	MU_RUN(test_cli_file_list_and_replay);
	MU_RUN(test_cli_an_empty_hashfile_name_is_refused);
	MU_RUN(test_cli_a_list_on_a_closed_stdin_is_refused);
	MU_RUN(test_cli_help_version_and_usage);
	MU_RUN(test_config_the_stored_scan_config_round_trips);
	MU_RUN(test_config_storage_defaults_print_every_pool);
	MU_RUN(test_config_each_pool_takes_its_option_then_io_threads_then_auto);
	MU_RUN(test_config_a_pool_option_beats_io_threads_in_either_order);
	MU_RUN(test_config_each_slice_comes_from_the_frozen_config);
	MU_RUN(test_config_slice_flags_follow_their_options);
	MU_RUN(test_cli_environment);
	MU_RUN(test_dbfile_a_handle_knows_whether_it_is_in_memory);
	MU_RUN(test_dbfile_thread_lock_stats_count_the_calling_thread);
	MU_RUN(test_dbfile_lock_stats_add_since_adds_the_difference);
	MU_RUN(test_dbfile_lock_hold_bucket_splits_at_each_decade);
	MU_RUN(test_dbfile_lock_timing_times_each_hold_while_on);
	MU_RUN(test_dbfile_checkpoint_says_how_many_frames_the_wal_holds);
	MU_RUN(test_cli_one_option_sets_only_its_field);
	MU_RUN(test_cli_one_is_the_smallest_size_and_count);
	MU_RUN(test_cli_a_second_hashfile_replaces_the_first);
	MU_RUN(test_report_durations_are_milliseconds_below_a_second);
	MU_RUN(test_report_json_strings_escape_quotes_controls_and_raw_bytes);
	MU_RUN(test_report_a_history_row_shows_a_degraded_run);
	MU_RUN(test_report_json_metrics_of_a_hashfile);
	MU_RUN(test_report_history_of_a_hashfile);
	MU_RUN(test_report_figures_are_one_snapshot_while_a_scan_commits);
	MU_RUN(test_report_the_hashfile_is_closed_before_the_first_line);
	MU_RUN(test_report_a_query_that_fails_is_an_error_and_not_a_zero);
	MU_RUN(test_report_list_escapes_the_names);
	MU_RUN(test_report_stats_show_the_stored_scan_and_unused_block_hashes);
	MU_RUN(test_report_a_missing_hashfile_is_not_created);
	MU_RUN(test_report_prune_block_hashes_measures_after_closing);
	MU_RUN(test_report_scan_skips_error_buckets_always_the_rest_with_v);
	MU_RUN(test_report_lost_output_is_noticed_but_not_a_gone_reader);
	MU_RUN(test_report_a_closed_standard_fd_is_not_the_next_file_opened);
	MU_RUN(test_hashfile_admin_exists_names_what_is_missing);
	MU_RUN(test_hashfile_admin_rm_resolves_relative_names_and_reports_misses);
	MU_RUN(test_hashfile_admin_rm_reads_names_from_stdin);
	MU_RUN(test_hashfile_admin_rm_a_dash_among_names_is_a_file);
	MU_RUN(test_hashfile_admin_an_unreadable_list_is_an_error);
	MU_RUN(test_hashfile_admin_rm_on_a_missing_hashfile_creates_none);
	MU_RUN(test_hashfile_admin_stdin_lines_have_no_length_limit);
	MU_RUN(test_scan_config_options_spell_each_stored_setting);
	MU_RUN(test_scan_config_missing_roots_are_dropped_and_counted);
	MU_RUN(test_scan_config_an_empty_root_is_away_but_scanned);
	MU_RUN(test_scan_config_a_replay_without_d_prints_the_whole_command);
	MU_RUN(test_scan_config_the_printed_command_leaves_out_missing_roots);
	MU_RUN(test_scan_config_the_printed_command_keeps_empty_roots);
	MU_RUN(test_scan_config_a_stored_pattern_that_no_longer_parses_stops);
	MU_RUN(test_scan_config_store_then_replay);
	MU_RUN(test_dedupe_driver_the_watermark_stops_at_a_failed_window);
	MU_RUN(test_dedupe_driver_the_rows_of_a_root_that_is_away_stay);
	MU_RUN(test_dedupe_driver_a_pass_left_out_keeps_its_watermark);
	MU_RUN(test_dedupe_driver_each_batch_of_the_files_moves_the_place);
	MU_RUN(test_dedupe_driver_a_stopped_pass_comes_before_the_next);
	MU_RUN(test_dedupe_driver_a_window_is_cut_to_what_a_pass_has_left);
	MU_RUN(test_dedupe_driver_the_last_batch_of_the_files_moves_the_mark);
	MU_RUN(test_dedupe_driver_the_rest_of_a_stopped_pass_then_a_new_one);
	MU_RUN(test_dedupe_driver_each_window_is_done_with_its_last_batch);
	MU_RUN(test_dedupe_driver_an_interrupt_ends_the_loads);
	MU_RUN(test_dedupe_driver_the_work_is_counted_for_each_pass);
	MU_RUN(test_dedupe_driver_no_pass_is_ahead_of_the_whole_file_one);
	MU_RUN(test_dedupe_driver_the_watermark_stops_at_a_failed_write);
	MU_RUN(test_dedupe_driver_the_next_window_is_one_with_a_file);
	MU_RUN(test_dedupe_driver_a_lost_window_fails_the_run);
	MU_RUN(test_dedupe_driver_an_unknown_highest_generation_fails_the_run);
	MU_RUN(test_dedupe_driver_a_scan_without_a_writer_fails);
	MU_RUN(test_dedupe_driver_files_to_retry_move_above_the_watermark);
	MU_RUN(test_dedupe_driver_files_to_retry_fill_several_generations);
	MU_RUN(test_dedupe_driver_a_failed_requeue_moves_nothing);
	MU_RUN(test_dedupe_driver_retries_that_cannot_be_stored_fail_the_run);
	MU_RUN(test_dedupe_driver_report_mode_prints_the_groups);
	MU_RUN(test_dedupe_driver_quiet_report_mode_loads_nothing);
	MU_RUN(test_dedupe_driver_quiet_verbose_report_mode_still_loads);
	MU_RUN(test_dedupe_driver_scan_stats_count_the_phases_own_lock_takes);
	MU_RUN(test_dedupe_driver_a_scan_cut_short_counts_the_files_it_hashed);
	MU_RUN(test_scan_config_a_replay_stops_on_what_it_cannot_apply);
	MU_RUN(test_scan_config_can_replay_asks_before_the_open);
}

/*
 *     ./test [--list | [--stop] [NAME...]]
 *
 * All tests, or the named ones, in the suite's order; --stop ends with the
 * first one that fails. --list prints the names. For scripts/mutate/replay.py,
 * which runs the test a bug's block names before the rest.
 */
static struct {
	bool	list, stop;
	char	**names;		/* NULL: all */
	unsigned int found;
} selection;

bool mu_selected(const char *test)
{
	if (selection.list) {
		puts(test);
		return false;
	}
	if (selection.names) {
		if (!g_strv_contains((const char *const *)selection.names, test))
			return false;
		selection.found++;
	}
	return !(selection.stop && minunit_fail);
}

static bool select_tests(char **arg)
{
	if (*arg && !strcmp(*arg, "--list")) {
		selection.list = true;
		return !arg[1];
	}
	if (*arg && !strcmp(*arg, "--stop")) {
		selection.stop = true;
		arg++;
	}
	if (*arg)
		selection.names = arg;
	return !*arg || **arg != '-';
}

int main(int argc [[maybe_unused]], char *argv[]) {
	if (!select_tests(argv + 1)) {
		fprintf(stderr, "usage: test [--list | [--stop] [NAME...]]\n");
		return 2;
	}
	exec_path = argv[0];
	test_hooks_load();	/* as oans's main() does, before any thread */
	init_filerec();		/* this thread owns the filerec registry */
	/*
	 * No idle pool threads, as oans_tsan_init() does for a TSAN build: a
	 * search thread keeps its hashfile handle in a thread-local, which its
	 * pool's end closes. oans has one search pool; reused by the next
	 * test's, such a thread would read the closed handle.
	 */
	g_thread_pool_set_max_unused_threads(0);
	oans_tsan_init();
	MU_RUN_SUITE(test_suite);
	if (selection.list)
		return 0;
	/* Green without having run what was asked for would say nothing. */
	if (selection.names && selection.found != g_strv_length(selection.names)) {
		fprintf(stderr, "test: %u of the %u named tests exist\n",
			selection.found, g_strv_length(selection.names));
		return 2;
	}
	MU_REPORT();
	/*
	 * Flushed here, not by exit(): LeakSanitizer checks in an atexit
	 * handler and dies on a leak before stdio is flushed, and a check that
	 * failed often skips a free. Piped, the summary line was lost with it.
	 */
	(void)fflush(stdout);
	return MU_EXIT_CODE;
}
