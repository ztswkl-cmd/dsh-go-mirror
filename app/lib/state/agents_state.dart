// DSH native subagents of the active host: the lineage behind the chat header's
// 「N 个子代理」 capsule, the lineage sheet and the conversation details' 子代理 tab.
// See packages/dsh_client/lib/src/agents_api.dart for the wire side.
//
// The lineage is built from the session list the app already keeps
// (`session/list` lists subagent children with their parent and carries the
// `subagentCatalog`, `subagentTiming` and `subagent` projection hints), so no
// extra requests are needed.

import 'package:dsh_client/dsh_client.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../l10n/l10n.dart';
import 'connection_state.dart';
import 'host_sessions_state.dart';
import 'sessions_state.dart';

/// What a subagent is doing, as the chip says it.
enum AgentRunState {
  running,
  completed,
  failed,
  idle;

  String get label => switch (this) {
    running => appL10n.commonRunning,
    completed => appL10n.commonCompleted,
    failed => appL10n.stateAgentError,
    idle => appL10n.stateNotRunning,
  };
}

String subagentModeLabel(SubagentMode mode) => switch (mode) {
  SubagentMode.oneShot => appL10n.stateAgentOneShot,
  SubagentMode.continuable => appL10n.stateAgentContinuable,
  SubagentMode.external => appL10n.stateAgentExternal,
  SubagentMode.unknown => appL10n.stateSubagent,
};

/// One child in a lineage tree.
class SubagentNode {
  const SubagentNode({
    required this.id,
    required this.parentId,
    required this.label,
    required this.mode,
    required this.state,
    this.title,
    this.timing,
    this.createdAt,
    this.children = const [],
  });

  final String id;
  final String parentId;

  /// The creation label (the task the parent gave it), else its title.
  final String label;
  final SubagentMode mode;
  final AgentRunState state;

  /// The child's own session title, when it differs from [label].
  final String? title;
  final SubagentTiming? timing;
  final DateTime? createdAt;
  final List<SubagentNode> children;

  /// External tasks have no local conversation.
  bool get openable => mode != SubagentMode.external;
  bool get running => state == AgentRunState.running;

  SubagentAddress get address => SubagentAddress(parentSessionId: parentId, childSessionId: id, mode: mode);

  /// This node and every descendant, depth first.
  Iterable<SubagentNode> get flattened sync* {
    yield this;
    for (final child in children) {
      yield* child.flattened;
    }
  }
}

AgentRunState _stateOf(SessionSummary? summary) {
  if (summary == null) return AgentRunState.idle;
  if (summary.running) return AgentRunState.running;
  return switch (summary.projections.subagentTiming?.lastTurnCompleted) {
    true => AgentRunState.completed,
    false => AgentRunState.failed,
    null => AgentRunState.idle,
  };
}

/// The direct children of [parentId] (and theirs, recursively): the parent's
/// catalog first, in creation order, then listed children the catalog does
/// not name yet.
List<SubagentNode> buildLineage(
  String parentId,
  Map<String, SessionSummary> sessions, {
  int depth = 0,
  Set<String>? seen,
}) {
  if (depth > 8) return const [];
  // Build once per snapshot traversal; even a leaf used to scan every host
  // session again. Keep this local so deletion/reparenting needs no cache invalidation.
  final childrenByParent = <String, List<SessionSummary>>{};
  for (final session in sessions.values) {
    final parent = session.parentSessionId;
    if (session.isSubagent && parent != null) {
      (childrenByParent[parent] ??= []).add(session);
    }
  }
  return _buildLineage(parentId, sessions, childrenByParent, depth, seen ?? <String>{parentId});
}

List<SubagentNode> _buildLineage(
  String parentId,
  Map<String, SessionSummary> sessions,
  Map<String, List<SessionSummary>> childrenByParent,
  int depth,
  Set<String> visited,
) {
  if (depth > 8) return const [];
  final parent = sessions[parentId];
  final entries = <SubagentCatalogEntry>[...?parent?.projections.subagentCatalog];
  final named = {for (final e in entries) e.id};
  final extra = [
    for (final s in childrenByParent[parentId] ?? const <SessionSummary>[])
      if (!named.contains(s.sessionId)) s,
  ]..sort((a, b) => a.updatedAt.compareTo(b.updatedAt));
  for (final s in extra) {
    final identity = s.projections.subagentIdentity;
    entries.add(
      SubagentCatalogEntry(id: s.sessionId, mode: identity?.mode ?? SubagentMode.unknown, label: identity?.label),
    );
  }
  final nodes = <SubagentNode>[];
  for (final entry in entries) {
    if (!visited.add(entry.id)) continue;
    final summary = sessions[entry.id];
    final identity = summary?.projections.subagentIdentity;
    final title = summary?.title?.trim();
    final label = entry.label ?? identity?.label ?? title;
    final mode = entry.mode == SubagentMode.unknown && identity != null ? identity.mode : entry.mode;
    nodes.add(
      SubagentNode(
        id: entry.id,
        parentId: parentId,
        label: label == null || label.isEmpty ? appL10n.stateSubagent : label,
        mode: mode,
        state: mode == SubagentMode.external ? AgentRunState.idle : _stateOf(summary),
        title: title == null || title.isEmpty || title == label ? null : title,
        timing: summary?.projections.subagentTiming,
        createdAt: entry.createdAt,
        children: _buildLineage(entry.id, sessions, childrenByParent, depth + 1, visited),
      ),
    );
  }
  return nodes;
}

/// The lineage under one conversation.
final subagentLineageProvider = Provider.autoDispose.family<List<SubagentNode>, String>((ref, parentId) {
  final sessions = ref.watch(hostSessionsProvider);
  return buildLineage(parentId, sessions);
});

/// A child conversation's place under its parent.
class SubagentParent {
  const SubagentParent({required this.address, required this.label, required this.parentTitle});

  final SubagentAddress address;

  /// The child's creation label (header title).
  final String label;
  final String parentTitle;
}

/// Where [sessionId] sits when it is a subagent child; null for a root
/// conversation (or one the session list doesn't know yet).
final subagentParentProvider = Provider.autoDispose.family<SubagentParent?, String>((ref, sessionId) {
  final sessions = ref.watch(hostSessionsProvider);
  final self = sessions[sessionId];
  final parentId = self?.parentSessionId;
  if (self == null || !self.isSubagent || parentId == null) return null;
  final parent = sessions[parentId];
  SubagentCatalogEntry? entry;
  for (final e in parent?.projections.subagentCatalog ?? const []) {
    if (e.id == sessionId) entry = e;
  }
  final identity = self.projections.subagentIdentity;
  final label = entry?.label ?? identity?.label ?? self.title?.trim();
  final parentTitle = parent?.title?.trim();
  return SubagentParent(
    address: SubagentAddress(
      parentSessionId: parentId,
      childSessionId: sessionId,
      mode: entry?.mode ?? identity?.mode ?? SubagentMode.unknown,
    ),
    label: label == null || label.isEmpty ? appL10n.stateSubagent : label,
    parentTitle: parentTitle == null || parentTitle.isEmpty ? appL10n.stateParentChat : parentTitle,
  );
});

/// What the chat header shows for the current conversation.
class HeaderAgents {
  const HeaderAgents({this.parent, this.children = 0, this.running = 0});

  /// Set in a subagent conversation: the breadcrumb back.
  final SubagentParent? parent;

  /// Agents shown by the capsule and how many of them run (excluding the Lead).
  final int children;
  final int running;

  bool get isChild => parent != null;
  bool get isEmpty => !isChild && children == 0;

  @override
  bool operator ==(Object other) =>
      other is HeaderAgents &&
      other.parent?.address == parent?.address &&
      other.parent?.label == parent?.label &&
      other.parent?.parentTitle == parent?.parentTitle &&
      other.children == children &&
      other.running == running;

  @override
  int get hashCode => Object.hash(parent?.address, parent?.label, parent?.parentTitle, children, running);
}

final headerAgentsProvider = Provider.autoDispose.family<HeaderAgents, String>((ref, sessionId) {
  final sessions = ref.watch(hostSessionsProvider);
  if (sessions.isEmpty) return const HeaderAgents();
  final parent = ref.watch(subagentParentProvider(sessionId));
  final children = ref.watch(subagentLineageProvider(sessionId));
  return HeaderAgents(parent: parent, children: children.length, running: children.where((c) => c.running).length);
});

// -----------------------------------------------------------------------------
// Navigation

/// Opens [address]'s child conversation in the chat: routes it through its
/// parent, then makes it current.
void selectSubagent(WidgetRef ref, SubagentAddress address) {
  ref.read(activeConnectionProvider).value?.client.routeSubagent(address);
  ref.read(currentSessionProvider.notifier).select(address.childSessionId);
}

/// Opens [sessionId] (a root conversation, or a child the session list
/// knows) in the chat.
void selectConversation(WidgetRef ref, String sessionId) {
  final parent = ref.read(subagentParentProvider(sessionId));
  if (parent != null) {
    selectSubagent(ref, parent.address);
  } else {
    ref.read(currentSessionProvider.notifier).select(sessionId);
  }
}
