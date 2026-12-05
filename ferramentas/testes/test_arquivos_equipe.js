const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '../../firmware/equipe-s3/web/app.js'), 'utf8');
const section = (start, end) => {
  const a = source.indexOf(start), b = source.indexOf(end, a);
  assert(a >= 0 && b > a);
  return source.slice(a, b);
};
const now = 25000;
const context = vm.createContext({TextDecoder, AbortController, Date: {now: () => now}, state: {}});
vm.runInContext(section('  function confirmarMestreIndisponivel', '  async function masterQuery') +
  section('  function extrairResultados', '  function downloadArchive'), context);

const log = Buffer.from('BOOT sessao=01234567 firmware=1.3.12\nEVENTO_LOG ordem=1\n');
const rodape = Buffer.from('627e5c47');
const fluxo = Buffer.concat([log, rodape]);
for (let posicao = 0; posicao <= fluxo.length; ++posicao) {
  const verificacao = context.verificarFluxoLog();
  const primeira = verificacao.add(fluxo.subarray(0, posicao), log.length);
  const segunda = verificacao.add(fluxo.subarray(posicao), log.length - primeira.length);
  assert.deepEqual(Buffer.concat([primeira, segunda]), log);
  verificacao.concluir();
}
const corrompido = Buffer.from(fluxo);
corrompido[10] ^= 1;
const verificacao = context.verificarFluxoLog();
verificacao.add(corrompido, log.length);
assert.throws(() => verificacao.concluir(), /integridade/);
assert.throws(() => context.verificarFluxoLog().add(Buffer.alloc(64), 64), /zerados/);

assert.equal(context.confirmarMestreIndisponivel(), false);
assert.equal(context.confirmarMestreIndisponivel(), false);
context.state.telemetry = {valido: true, idade_ms: 100};
context.state.telemetryReceivedAt = now - 1000;
assert.equal(context.confirmarMestreIndisponivel(), false);
context.state.telemetryReceivedAt = now - 5000;
assert.equal(context.confirmarMestreIndisponivel(), true);

const fixtures = [
  [
    'ensaios_veiculo,2\ninicio_sessao,1,motorista,"João, J.",observacao,"úmido"\n' +
    'sessao,tempo_s\n1,0.000\nresultado,sessao,motorista,distancia_km\n' +
    'resumo,1,"João, J.",2.0\n\ninicio_sessao,2,motorista,"Ana"\n' +
    'resultado,sessao,motorista,distancia_km\nresumo,2,"Ana",3.5\n',
    'sessao,motorista,distancia_km\r\n1,"João, J.",2.0\r\n2,"Ana",3.5\r\n',
  ],
  [
    'registro,ciclo,condutor\namostra,1,Ana\nresumo,1,Ana\n',
    'registro,ciclo,condutor\r\nresumo,1,Ana\r\n',
  ],
];
for (const [csv, expected] of fixtures) {
  const resultados = context.extrairResultados();
  for (const byte of Buffer.from(csv)) resultados.add(Uint8Array.of(byte));
  assert.equal(resultados.csv(), expected);
}
const conclusao = context.extrairResultados();
const arquivoConcluido = 'ensaios_veiculo,2\nresultado,sessao,motorista,distancia_km\nresumo,1,"Ana, A.",1.250\n' +
  '\nresultado_ensaio,sessoes_concluidas,distancia_km,consumo_medio_wh_km\ntotal_ensaio,1,1.250,20.0\n';
for (const byte of Buffer.from(arquivoConcluido)) conclusao.add(Uint8Array.of(byte));
assert.equal(conclusao.csv(), 'sessao,motorista,distancia_km\r\n1,"Ana, A.",1.250\r\n\r\n' +
  'sessoes_concluidas,distancia_km,consumo_medio_wh_km\r\n1,1.250,20.0\r\n');
const totaisParciais = context.extrairResultados();
totaisParciais.add(Buffer.from(arquivoConcluido.slice(0, -4)));
assert.equal(totaisParciais.csv(), 'sessao,motorista,distancia_km\r\n1,"Ana, A.",1.250\r\n');

const incompleto = context.extrairResultados();
incompleto.add(Buffer.from('ensaios_veiculo,2\nresultado,sessao,motorista\nresumo,1,A'));
assert.throws(() => incompleto.csv(), /ainda não tem sessões concluídas/);

async function verificarTentativas() {
  let respostas = [503, 200, 200];
  const pedidos = [], avisos = [];
  Object.assign(context, {
    setTimeout: (callback, ms) => ms <= 1500 ? setTimeout(callback, 0) : undefined,
    clearTimeout,
    set: (_id, text) => avisos.push(text),
    archiveBusy: () => {},
    fetch: async (_url, options) => {
      pedidos.push(options.body);
      const status = respostas.shift();
      return {ok: status === 200, status, json: async () => ({erro: 'Falha HTTP ' + status})};
    },
  });
  vm.runInContext('let archiveController=null;\n' +
    section('  async function requestArchive', '  function listArchives'), context);
  let recebimentos = 0;
  await context.requestArchive('esp_00000001.log', async () => {
    if (++recebimentos === 1) {
      const erro = Error('Fluxo incompleto');
      erro.retryable = true;
      throw erro;
    }
  }, {kind: '0', download: true});
  assert.equal(recebimentos, 2);
  assert.deepEqual(pedidos, Array(3).fill('0\nesp_00000001.log'));
  assert.equal(avisos.filter(texto => texto.includes('Tentando novamente')).length, 2);

  respostas = [404];
  await context.requestArchive('arquivo_ausente.csv', () => assert.fail(), {kind: '1'});
  assert.equal(pedidos.length, 4);
  assert.equal(avisos.at(-1), 'Falha HTTP 404');
}
async function verificarEncerramento() {
  const pedidos = [];
  const elementos = new Map();
  function elemento(id) {
    if (!elementos.has(id)) elementos.set(id, {
      value: '', addEventListener() {}, querySelectorAll: () => [], closest() { return this; },
      scrollIntoView() {}, classList: {toggle() {}},
    });
    return elementos.get(id);
  }
  elemento('autonomy-form').elements = {namedItem: () => ({value: 'manual'})};
  elemento('autonomy-type').value = '2';
  elemento('autonomy-surface').value = '0';
  elemento('autonomy-driver').value = 'Ana';
  const respostas = [
    {estado: 2, arquivo: 'asfalto.csv', ciclo: 1},
    {estado: 6, arquivo: 'asfalto.csv'},
  ];
  const painel = vm.createContext({
    AbortController, setTimeout: () => 0, clearTimeout: () => {},
    $: elemento, set: (id, text) => { elemento(id).textContent = text; },
    document: {hidden: true}, commandCardOpen: () => false,
    number: String, format: (value, unit) => value + ' ' + unit,
    badge: (id, text) => { elemento(id).textContent = text; },
    renderDeviceFacts: (element, facts) => { element.facts = facts; },
    bytesLength: s => Buffer.byteLength(s), confirm: () => true,
    fetch: async (_url, {body}) => {
      pedidos.push(body);
      const resposta = respostas.shift();
      return {ok: true, json: async () => ({ok: true, cartao_disponivel: true, ...resposta})};
    },
  });
  const markup = fs.readFileSync(path.join(__dirname, '../../firmware/equipe-s3/web/index.html'), 'utf8');
  assert.doesNotMatch(markup, /name="autonomy-mode"/);
  assert.match(markup, /id="autonomy-close"[^>]*>Encerrar ensaio/);
  vm.runInContext(section('  const autonomyStates', '  function preparedNetwork'), painel);
  painel.receiveAutonomy({estado: 0, cartao_disponivel: true});
  elemento('autonomy-name').value = 'asfalto';
  painel.renderAutonomy();
  assert.equal(elemento('autonomy-start').disabled, false);
  await painel.commandAutonomy('start');
  assert.equal(pedidos[0], 'gravar\nasfalto\n2\n0\n0\n0\nAna\n');
  assert.equal(elemento('autonomy-close').disabled, false);
  await painel.commandAutonomy('close');
  assert.equal(pedidos[1], 'encerrar\nasfalto');
  assert.equal(elemento('autonomy-close').disabled, true);
  assert.equal(elemento('autonomy-stop').hidden, true);
  painel.receiveAutonomy({estado: 7, arquivo: 'asfalto.csv', ciclo: 1, cartao_disponivel: true,
    velocidade_media_kmh: 12.5, tempo_ms: 60000});
  assert.equal(elemento('autonomy-result').hidden, false);
  assert.equal(elemento('autonomy-result-title').textContent, 'Resultado do ensaio · asfalto.csv');
  assert.equal(elemento('autonomy-result-fields').facts.find(([nome]) => nome === 'Velocidade média')[1], '12.5 km/h');
  assert.equal(elemento('autonomy-start').disabled, true);
  painel.selectAutonomyFile('outro.csv');
  assert.equal(elemento('autonomy-start').disabled, false);
}

Promise.all([verificarTentativas(), verificarEncerramento()])
  .then(() => console.log('Resultados dos ensaios, encerramento, conexão e downloads: OK'))
  .catch(error => { console.error(error); process.exitCode = 1; });
