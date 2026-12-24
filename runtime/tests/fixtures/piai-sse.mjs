// Synthetic pi-ai stream fixtures for the partial-usage tests.
import assert from 'node:assert/strict';

export function piAiSse(api, { incomplete = false,
  completionUsage = { prompt_tokens: 4, completion_tokens: 2, total_tokens: 6, prompt_tokens_details: { cached_tokens: 0 } } } = {}) {
  const text = 'PI_AI_SOURCE_REPLY', model = 'chosen-piai-model';
  let events;
  if (api === 'openai-completions') {
    const frame = { id: 'synthetic-completion', object: 'chat.completion.chunk', created: 0, model };
    events = [{ ...frame, choices: [{ index: 0, delta: { role: 'assistant', content: text }, finish_reason: null }] },
      ...incomplete ? [] : [{ ...frame, choices: [{ index: 0, delta: {}, finish_reason: 'stop' }],
        ...completionUsage === null ? {} : { usage: completionUsage } }]];
  } else if (api === 'openai-responses') {
    const item = { type: 'message', id: 'synthetic-message', role: 'assistant', status: 'completed',
      content: [{ type: 'output_text', text, annotations: [] }] };
    events = [{ type: 'response.created', response: { id: 'synthetic-response', model, status: 'in_progress' } },
      { type: 'response.output_item.added', output_index: 0, item: { ...item, content: [] } },
      { type: 'response.output_text.delta', output_index: 0, content_index: 0, delta: text },
      { type: 'response.output_item.done', output_index: 0, item },
      ...incomplete ? [] : [{ type: 'response.completed', response: { id: 'synthetic-response', model, status: 'completed',
        output: [item], usage: { input_tokens: 4, output_tokens: 2, total_tokens: 6, input_tokens_details: { cached_tokens: 0 } } } }]];
  } else {
    assert.equal(api, 'anthropic-messages');
    events = [{ type: 'message_start', message: { id: 'synthetic-message', type: 'message', role: 'assistant', model,
      content: [], stop_reason: null, stop_sequence: null,
      usage: { input_tokens: 4, output_tokens: 0, cache_read_input_tokens: 0, cache_creation_input_tokens: 0 } } },
      { type: 'content_block_start', index: 0, content_block: { type: 'text', text: '' } },
      { type: 'content_block_delta', index: 0, delta: { type: 'text_delta', text } },
      { type: 'content_block_stop', index: 0 },
      { type: 'message_delta', delta: { stop_reason: 'end_turn', stop_sequence: null }, usage: { output_tokens: 2 } },
      ...incomplete ? [] : [{ type: 'message_stop' }]];
  }
  return new Response(events.map(event => `${event.type ? `event: ${event.type}\n` : ''}data: ${JSON.stringify(event)}\n\n`).join('') +
    (api === 'openai-completions' && !incomplete ? 'data: [DONE]\n\n' : ''),
    { status: 200, headers: { 'content-type': 'text/event-stream' } });
}
