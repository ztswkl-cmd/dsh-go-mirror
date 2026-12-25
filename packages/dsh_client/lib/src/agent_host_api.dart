import 'connection.dart';
import 'errors.dart';
import 'json.dart';

/// Where a running host is, as its `host.json` says.
class AgentHostPlace {
  const AgentHostPlace({required this.port, required this.token});

  static AgentHostPlace? parse(String? text) {
    final json = asMapOrEmpty(tryDecodeJson(text ?? ''));
    final uri = Uri.tryParse(asString(json['url']) ?? ''), token = asString(json['token']);
    return uri == null || !uri.hasPort || token == null ? null : AgentHostPlace(port: uri.port, token: token);
  }

  /// On the computer's own loopback.
  final int port;
  final String token;

  /// To the host through [forward], a local address that leads to [port].
  DshConnection connection(Uri forward) {
    final authority = '127.0.0.1:$port';
    return DshConnection(
      forward,
      hostHeader: authority,
      cookie: DshCookie(name: 'dsh-go-agents-auth', value: token, authority: authority),
    );
  }
}

extension AgentHostPing on DshConnection {
  static const _path = '/dsh-go/v1/agent-host';

  /// Liveness check without asking the host to query installed state or OS login items.
  Future<void> agentHostPing({Duration timeout = const Duration(seconds: 10)}) async {
    final response = await get(_path, query: const {'ping': '1'}, timeout: timeout);
    final json = asMapOrEmpty(tryDecodeJson(response.text));
    if (response.statusCode == 200) {
      if (json['v'] is int && json['version'] is String) return;
      throw const DshProtocolException('invalid agent host ping');
    }
    throw DshHttpException(
      response.statusCode,
      asString(asMapOrEmpty(json['error'])['message']) ?? 'the agent host refused',
    );
  }

}
