// Every session of the active host by id, subagent children included.
//
// Built from the session list the app already keeps; the chat header and the
// conversation panel read it to tell a subagent child from a root conversation.

import 'package:dsh_client/dsh_client.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import 'connection_state.dart';
import 'sessions_state.dart';

/// Every session of the active host by id, subagent children included.
final hostSessionsProvider = Provider<Map<String, SessionSummary>>((ref) {
  if (ref.watch(activeConnectionProvider).value == null) return const {};
  ref.watch(sessionsProvider);
  final all = ref.read(sessionsProvider.notifier).allSessions;
  return {for (final s in all) s.sessionId: s};
});
