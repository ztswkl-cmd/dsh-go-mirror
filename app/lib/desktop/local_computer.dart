// This computer as the desktop app's host (docs/design/desktop.md): its gateway, the phones
// it pairs and the DSH it runs.
//
// The host that ran here was the app's bundled agent host, and it went with the external
// agents it served: the controller stays so the screens that talk to this computer keep
// compiling, and every call on it is a quiet no-op.

import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_riverpod/misc.dart' show Override;

import '../state/hosts_state.dart' show HostRef, defaultHostProvider;
import 'this_computer.dart';

class LocalComputerController extends ThisComputerController {
  /// Nothing on this computer answers the gateway any more: the screens that read it show
  /// this computer with no devices rather than a host on its way up.
  @override
  ThisComputer build() => const ThisComputer(phase: ThisComputerPhase.ready);

  /// Nothing runs on this computer any more, so quitting has nothing to shut down.
  Future<void> stopForQuit() async {}

  @override
  Future<void> retry() async {}

  @override
  Future<void> pair() async {}

  @override
  Future<void> cancelPairing() async {}

  @override
  Future<void> join(String link, {String? relayToken}) async {}

  @override
  Future<void> rename(String name) async {}

  @override
  Future<void> remove(String deviceId) async {}

  @override
  Future<void> configureRelay({
    bool? enabled,
    String? url,
    bool clearUrl = false,
    String? token,
    bool clearToken = false,
  }) async {}

  // The firewall and DSH Remote account calls keep the base class's quiet defaults.
}

final localComputerProvider = NotifierProvider<LocalComputerController, ThisComputer>(LocalComputerController.new);

/// What the desktop app puts over the providers so that this computer is the host of the app,
/// and the one it starts on.
List<Override> thisComputerOverrides() => [
  defaultHostProvider.overrideWithValue(HostRef.thisComputer),
  thisComputerProvider.overrideWith(LocalComputerController.new),
];
