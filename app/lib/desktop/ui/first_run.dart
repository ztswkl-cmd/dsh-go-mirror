// The desktop setup wizard: lets you preview theme & background habits, pairs your phone
// (with optional Windows Firewall allow), and confirms everything in one calm glass card.

import 'package:dsh_client/dsh_client.dart' show GatewayDevice;
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';

import '../../l10n/l10n.dart';
import '../../ui/common/fluid_bits.dart' show DrawnCheck;
import '../../ui/shell/brand_mark.dart';
import '../../ui/theme/theme.dart';
import 'desktop_bits.dart';
import 'first_run_steps.dart';

class DesktopFirstRun extends ConsumerStatefulWidget {
  const DesktopFirstRun({super.key, required this.onDone});

  final VoidCallback onDone;

  @override
  ConsumerState<DesktopFirstRun> createState() => _DesktopFirstRunState();
}

class _DesktopFirstRunState extends ConsumerState<DesktopFirstRun> {
  static const _stepCount = 3;
  int _step = 0;
  bool _forward = true;
  GatewayDevice? _phone;

  void _go(int step) {
    final target = step.clamp(0, _stepCount - 1);
    if (target == _step) return;
    setState(() {
      _forward = target >= _step;
      _step = target;
    });
  }

  @override
  Widget build(BuildContext context) {
    final l10n = context.l10n, theme = Theme.of(context);
    final scheme = theme.colorScheme;
    final colors = DshColors.of(context);
    final page = switch (_step) {
      0 => DesktopSetupPrefsStep(key: const ValueKey(0), onNext: () => _go(1)),
      1 => DesktopSetupPhoneStep(
        key: const ValueKey(1),
        onArrived: (device) => setState(() => _phone = device),
        onBack: () => _go(0),
        onNext: () => _go(2),
        phone: _phone,
      ),
      _ => DesktopSetupReadyStep(
        key: const ValueKey(2),
        phone: _phone,
        onBack: () => _go(1),
        onStart: widget.onDone,
      ),
    };
    final slideBegin = Offset(_forward ? 0.035 : -0.035, 0);

    return Material(
      type: MaterialType.transparency,
      child: Stack(
        fit: StackFit.expand,
        children: [
          IgnorePointer(child: _AmbientGlow(step: _step)),
          LayoutBuilder(
            builder: (context, box) {
              // The bare 40px title bar sits above this body; a slight upward shift balances
              // top and bottom margins against the full window frame.
              final lift = box.maxHeight >= 560 ? 18.0 : 0.0;
              return SingleChildScrollView(
                child: ConstrainedBox(
                  constraints: BoxConstraints(minHeight: box.maxHeight),
                  child: Padding(
                    padding: EdgeInsets.fromLTRB(36, 20, 36, 24 + lift),
                    child: Center(
                      child: ConstrainedBox(
                        constraints: const BoxConstraints(maxWidth: 700),
                        child: GlassSurface(
                          tier: GlassTier.card,
                          borderRadius: AppShape.radiusXl,
                          padding: const EdgeInsets.symmetric(horizontal: 38, vertical: 30),
                          child: Column(
                            mainAxisSize: MainAxisSize.min,
                            crossAxisAlignment: CrossAxisAlignment.stretch,
                            children: [
                              Row(
                                children: [
                                  const BrandMark(size: 46, tile: true),
                                  const SizedBox(width: 14),
                                  Expanded(
                                    child: Column(
                                      crossAxisAlignment: CrossAxisAlignment.start,
                                      children: [
                                        Text(
                                          l10n.desktopWelcome,
                                          style: theme.textTheme.titleLarge?.copyWith(fontWeight: FontWeight.w600),
                                        ),
                                        const SizedBox(height: 2),
                                        Text(
                                          l10n.desktopWelcomeText,
                                          style: theme.textTheme.bodySmall?.copyWith(color: colors.textTertiary),
                                        ),
                                      ],
                                    ),
                                  ),
                                  const SizedBox(width: 12),
                                  DecoratedBox(
                                    decoration: ShapeDecoration(
                                      color: scheme.primary.withValues(alpha: 0.10),
                                      shape: StadiumBorder(
                                        side: BorderSide(color: scheme.primary.withValues(alpha: 0.24), width: 0.7),
                                      ),
                                    ),
                                    child: Padding(
                                      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 4),
                                      child: Text(
                                        '${_step + 1} / $_stepCount',
                                        style: AppType.tabular(
                                          theme.textTheme.labelSmall!.copyWith(
                                            color: scheme.primary,
                                            fontWeight: FontWeight.w600,
                                          ),
                                        ),
                                      ),
                                    ),
                                  ),
                                ],
                              ),
                              const SizedBox(height: 22),
                              _Steps(
                                step: _step,
                                labels: [
                                  l10n.desktopStepPrefs,
                                  l10n.desktopStepPhone,
                                  l10n.desktopStepStart,
                                ],
                                onSelect: _go,
                              ),
                              const SizedBox(height: 24),
                              AnimatedSwitcher(
                                duration: AppMotion.of(context, AppMotion.page),
                                switchInCurve: AppMotion.enter,
                                switchOutCurve: AppMotion.exit,
                                layoutBuilder: (current, previous) =>
                                    Stack(alignment: Alignment.topCenter, children: [...previous, ?current]),
                                transitionBuilder: (child, animation) => FadeTransition(
                                  opacity: animation,
                                  child: SlideTransition(
                                    position: Tween(begin: slideBegin, end: Offset.zero).animate(animation),
                                    child: child,
                                  ),
                                ),
                                child: DefaultTextStyle.merge(style: theme.textTheme.bodyMedium, child: page),
                              ),
                            ],
                          ),
                        ),
                      ),
                    ),
                  ),
                ),
              );
            },
          ),
        ],
      ),
    );
  }
}

/// Subtle theme-tinted dual radial backdrop glow that drifts gently per step.
class _AmbientGlow extends StatelessWidget {
  const _AmbientGlow({required this.step});

  final int step;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context);
    final scheme = theme.colorScheme;
    final dark = theme.brightness == Brightness.dark;
    final reduced = AppMotion.reduced(context);
    final duration = reduced ? Duration.zero : const Duration(milliseconds: 520);
    final x = -0.35 + step * 0.24;

    return Stack(
      fit: StackFit.expand,
      children: [
        AnimatedAlign(
          duration: duration,
          curve: AppMotion.glide,
          alignment: Alignment(x, -0.65),
          child: Container(
            width: 560,
            height: 420,
            decoration: BoxDecoration(
              gradient: RadialGradient(
                colors: [
                  scheme.primary.withValues(alpha: dark ? 0.15 : 0.085),
                  scheme.primary.withValues(alpha: 0),
                ],
              ),
            ),
          ),
        ),
        AnimatedAlign(
          duration: duration,
          curve: AppMotion.glide,
          alignment: Alignment(-x * 0.85, 0.72),
          child: Container(
            width: 480,
            height: 360,
            decoration: BoxDecoration(
              gradient: RadialGradient(
                colors: [
                  scheme.tertiary.withValues(alpha: dark ? 0.11 : 0.055),
                  scheme.tertiary.withValues(alpha: 0),
                ],
              ),
            ),
          ),
        ),
      ],
    );
  }
}

/// Three connected step tracks with completed checkmarks; past steps can be tapped directly.
class _Steps extends StatelessWidget {
  const _Steps({required this.step, required this.labels, required this.onSelect});

  final int step;
  final List<String> labels;
  final ValueChanged<int> onSelect;

  @override
  Widget build(BuildContext context) {
    final theme = Theme.of(context), scheme = theme.colorScheme, colors = DshColors.of(context);
    return Row(
      spacing: 10,
      children: [
        for (final (i, label) in labels.indexed)
          Expanded(
            child: MouseRegion(
              cursor: i != step ? SystemMouseCursors.click : MouseCursor.defer,
              child: GestureDetector(
                behavior: HitTestBehavior.opaque,
                onTap: i != step ? () => onSelect(i) : null,
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: [
                    ClipRRect(
                      borderRadius: BorderRadius.circular(2),
                      child: SizedBox(
                        height: 3,
                        child: Stack(
                          fit: StackFit.expand,
                          children: [
                            ColoredBox(color: desktopWell(context)),
                            AnimatedFractionallySizedBox(
                              duration: AppMotion.of(context, AppMotion.slow),
                              curve: AppMotion.glide,
                              alignment: Alignment.centerLeft,
                              widthFactor: i <= step ? 1 : 0,
                              child: ColoredBox(
                                color: i == step ? scheme.primary : scheme.primary.withValues(alpha: 0.45),
                              ),
                            ),
                          ],
                        ),
                      ),
                    ),
                    const SizedBox(height: 8),
                    Row(
                      children: [
                        Container(
                          width: 17,
                          height: 17,
                          alignment: Alignment.center,
                          decoration: BoxDecoration(
                            color: i < step
                                ? scheme.primary.withValues(alpha: 0.16)
                                : i == step
                                ? scheme.primary
                                : desktopWell(context),
                            shape: BoxShape.circle,
                          ),
                          child: i < step
                              ? DrawnCheck(size: 10, color: scheme.primary)
                              : Text(
                                  '${i + 1}',
                                  style: AppType.tabular(
                                    theme.textTheme.labelSmall!.copyWith(
                                      fontSize: 10,
                                      height: 1,
                                      fontWeight: FontWeight.w700,
                                      color: i == step ? scheme.onPrimary : colors.textTertiary,
                                    ),
                                  ),
                                ),
                        ),
                        const SizedBox(width: 6),
                        Expanded(
                          child: Text(
                            label,
                            maxLines: 1,
                            overflow: TextOverflow.ellipsis,
                            style: theme.textTheme.labelMedium?.copyWith(
                              color: i == step ? scheme.onSurface : colors.textTertiary,
                              fontWeight: i == step ? FontWeight.w600 : null,
                            ),
                          ),
                        ),
                      ],
                    ),
                  ],
                ),
              ),
            ),
          ),
      ],
    );
  }
}
