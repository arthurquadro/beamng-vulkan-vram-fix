# BeamNG.drive Vulkan VRAM & WDDM Fix (`vulkanVramFix`)

> 🇺🇸 **English version:** [README.md](README.md)

Uma solução híbrida em **C++20 (Layer Vulkan Nativa) + LuaJIT 2.1 (Alocação Zero)** (`v2.1.0`) para **BeamNG.drive** no modo **Vulkan** que elimina o **estouro progressivo dos pools de VRAM**, protege a VRAM do jogo contra **despejo para a RAM pelo Windows WDDM ("SWAP")** via reserva nativa DXGI e protege as limpezas contra **corridas assíncronas de Texture Streaming / câmera**.

- **100% em conformidade com a sincronização Vulkan (`v2.1.0`):** Nunca chama `vkDeviceWaitIdle` ou `vkQueueWaitIdle` de dentro da layer, nunca intercepta `vkQueueSubmit` nem `vkCreateSwapchainKHR`, e realiza **zero** mutação em parâmetros Vulkan por padrão (apenas por variáveis opt-in).
- **Funciona com ou sem a layer nativa C++20:** o controlador Lua (`vulkanVramFix.lua`) roda sozinho e ativa a reserva DXGI + telemetria em ~30 µs automaticamente quando `VK_LAYER_BEAMNG_vram_opt` está instalada.
- **Escopo estrito & não-destrutivo:** não altera nenhum arquivo original da Steam nem suas configurações gráficas; a DLL nativa ativa apenas dentro do `BeamNG.drive.x64.exe` e atua como passthrough sem sobrecarga para todos os outros aplicativos.
- **Zero dependências externas de runtime:** compilada com MinGW `g++` (`-march=x86-64 -mtune=generic`) em uma DLL Win64 autossuficiente importando estritamente `KERNEL32.dll` e `msvcrt.dll`, exportando apenas os 3 símbolos do loader Khronos.
- **Placas AMD, NVIDIA e Intel** (atua apenas no Vulkan; fica inativo automaticamente no DirectX 11 / DirectX 12).

---

## Por que Esse Problema Acontece (Causas Raiz no Binário e no WDDM)

A análise do executável `BeamNG.drive.x64.exe` (`v0.40.6.0`) combinada com telemetria real em uma **RX 580 8 GB (BAR de 256 MB)** revelou quatro gargalos combinados:

1. **Buffers aposentados e slabs de transferência acumulam até `waitIdleAndFreeResources()`:**
   - O `GFXVkDevice::endScene` (`0x140F0F580`) move handles dinâmicos de vertex/index buffer por quadro (`this+0x438` / `0x4b8`) para vetores aposentados (`this+0x4a0` / `0x528`), cujo destrutor (`freePool_4a0_528` @ `0x140EF5940`) só é chamado dentro de `GFXVkDevice::waitIdleAndFreeResources()` (`0x140F1A710`).
   - Slabs de staging de upload (`"Buffer volatile cpu"` / `0xe38`) acima de 20 blocos também permanecem retidos até `waitIdleAndFreeResources()`.
2. **Coletor nativo de VRAM órfão:**
   - `GFXVkDevice::vtable[+0x108]` (`0x140F10260` → `checkVmaHeapBudgets(0.85f)` @ `0x140F0ED80` → `waitIdleAndFreeResources()` @ `0x140F1A710`) dispara em **1 pulso** aos `85%` VMA, `SWAP >= 1 GiB` ou a cada 5 chamadas, mas seu único chamador é `GuiCanvas::repaintUIThrottled()` (`0x140446360`), acionado pelo jogo apenas na tela de carregamento.
3. **Risco com uploads assíncronos durante `waitIdleAndFreeResources()`:**
   - `waitIdleAndFreeResources()` sincroniza e destrava as filas antes de liberar buffers aposentados e blocos de memória. Disparar limpezas enquanto **Texture Streaming**, **spawn de veículos** ou **trocas de câmera/LOD** estão enviando dados na fila de transferência aumenta o risco de crash na GPU.
4. **Despejo pelo WDDM & desperdício de `1536 MB` no `transientPool`:**
   - Programas em segundo plano (Discord, navegador, overlays) disputam VRAM no Windows VidMm. Sem reserva explícita via DXGI, o Windows despeja alocações do BeamNG na RAM via PCIe (`SWAP`), enquanto `$gfx::transientPoolBudgetMB = 1536 MB` segura render targets temporários de prioridade `1.0f`.

---

## O que Mudou na `v2.1.0` (Desde a `v1.3.1`)

### Parte A — Layer Implícita Vulkan C++20 em Conformidade Total (`native/VkLayer_beamng_vram_opt.dll`)
- **Reserva de VRAM no WDDM (`IDXGIAdapter3::SetVideoMemoryReservation`):** Identifica a GPU exatamente pelo LUID (`VkPhysicalDeviceIDProperties`) e trava até 95% de `AvailableForReservation` (`3.616 MB` medidos na RX 580 8 GB) em uma thread Win32 de baixa prioridade, impedindo apps em segundo plano de roubarem VRAM do BeamNG (`dxgiLocalBudget` estável em `7.368 MB`).
- **Zero Sobrecarga e Zero Violações de Sincronização:** Nunca intercepta `vkQueueSubmit/2`, `vkQueueWaitIdle`, `vkDeviceWaitIdle`, `vkDestroyBuffer`, `vkDestroyImage` nem `vkCreate/DestroySwapchainKHR`, e nunca chama `vkDeviceWaitIdle` internamente — eliminando overhead no caminho crítico de submissão e erros de fence em swapchain.
- **Zero Mutação por Padrão:** `BEAMNG_VRAM_BOOST_PRIORITY` e `BEAMNG_VRAM_BUDGET_CUSHION_MB` vêm desligados (`0`) por padrão, passando `VkMemoryAllocateInfo` e `heapBudget` intactos ao driver salvo se ativados manualmente via variável de ambiente.
- **Telemetria Somente-Leitura em ~30 µs + Diagnóstico de Pools:** Exporta `vulkan_vram_layer_stats.txt` (`seq`, uso/orçamento/reserva DXGI, bytes por heap Vulkan `vkLocal`/`vkRebar`/`vkNonLocal`, e contadores atômicos lock-free `liveCmdPools`, `liveDescPools` e `liveAllocs`), eliminando chamadas pesadas a `Engine.Platform.getGPUAdaptersInfo()` (`vkEnumeratePhysicalDevices`) durante o gameplay.

### Parte B — Controlador LuaJIT 2.1 Zero-Alocação (`lua/ge/extensions/vulkanVramFix.lua`)
- **Ponte VFS para a Layer Nativa:** Lê `/vulkan_vram_layer_stats.txt` pelo VFS do BeamNG (`~30 µs`) com fallback automático para `Engine.Platform.getGPUAdaptersInfo()` quando a layer não está instalada, exibindo `vkLocal`, `cmdPools`, `descPools` e `allocs` no `status()` e nos logs de limpeza.
- **Proteção de Texture Streaming, Spawn e Troca de Câmera:** Substitui o antigo disparo em cortes de câmera por uma **carência de `2,5 s` pós-troca de câmera**, eleva `spawnGraceSec` para **`4,0 s`**, e verifica `Engine.Render.getTextureStreamingStats().pendingRequests == 0` em todas as camadas (ignorado apenas em emergência extrema: `>= 92,5%` VMA, `<= 0,85 GiB` livre ou `>= 1.800 MB` SWAP).
- **Agendamento Suave com SWAP Baixo (`85,2% → 89,5%`):** Mesmo quando a reserva DXGI mantém o SWAP abaixo de `1.032 MB`, adia suavemente a limpeza garantida de **1 pulso** entre `85,2%` e `89,5%` VMA por até `12 s`, aguardando desaceleração (`<= 3,5 m/s`) ou pausa com transferências ociosas.
- **Parada Rápida em Menu & Zero Alocações por Tick:** Interrompe bursts invisíveis em menus/pausa no primeiro pulso que realmente executa `waitIdleAndFreeResources()` (`>= 20 ms`), verifica o ganho após `0,25 s` e `>= 6` quadros, e elimina alocações por tick no LuaJIT com handles cacheados, stdlib localizada e tabelas reutilizáveis.

---

## Comportamento Comprovado e Testes de Hardware

- **Gameplay real (`BeamNG.drive v0.40.6.0`, RX 580 8 GB, West Coast USA e East Coast USA, Citybus + 7 Tráfego/Polícia, FSR 3 Custom):**
  - Layer nativa detectada via `/vulkan_vram_layer_stats.txt` (`DXGI res=3616 MB`, `vkLocal=3122–3634 MB`, `cmdPools=191–205`, `descPools=97–121`, `allocs=36–38`).
  - Zero erros `Failed to wait for fences` e zero crashes em múltiplas sessões contínuas; picos no menu de pausa limpos sob demanda (mais de `2.200 MB` de VRAM e `700 MB` de SWAP recuperados).
- **Testes automatizados na RX 580 real (`vulkan-1.dll`, autodescoberta `HKCU` em Medium integrity):**
  - **Modo ativo padrão:** `dxgiResMB=3616`, `prioBoosts=0`, `budgetAdj=0`, `vkLocal=20 MB → 0`, `vkNonLocal=4 MB → 0`, `liveCmdPools=3 → 0`, `liveDescPools=2 → 0`, `liveAllocs=3 → 0` (`SMOKE_TEST_OK`).
  - **Modo passthrough:** zero arquivos criados e zero interceptação fora do `BeamNG.drive.x64.exe`.
  - **Modo opt-in (`BOOST_PRIORITY=0.90`, `CUSHION_MB=128`):** `prioBoosts=1`, `budgetAdj=2` (`SMOKE_TEST_OK`).
  - **Higiene PE:** importa exclusivamente `KERNEL32.dll` e `msvcrt.dll`; exporta apenas os 3 símbolos do loader Khronos.

---

## Como Instalar

### Passo 1 — Instalar o Controlador Lua (Funciona Sozinho ou com a Layer Nativa)

#### Opção 1 — Instalação Fácil (`.zip`, Recomendada)
1. Baixe o arquivo `beamng_vulkan_vram_fix.zip` na aba [**Releases**](https://github.com/arthurquadro/beamng-vulkan-vram-fix/releases/latest).
2. Coloque o `.zip` (sem extrair) em:
   ```text
   %LOCALAPPDATA%\BeamNG\BeamNG.drive\current\mods\
   ```
3. Confirme que o mod está **Ativo** no Gerenciador de Mods do jogo.

#### Opção 2 — Instalação Descompactada (Código-Fonte)
1. Copie as pastas `scripts/` e `lua/` deste repositório para:
   ```text
   %LOCALAPPDATA%\BeamNG\BeamNG.drive\current\mods\unpacked\beamng_vulkan_vram_fix\
   ```

#### Opção 3 — Instalação Persistente na Raiz (Opcional para Power-Users)
1. Copie `lua/ge/extensions/vulkanVramFix.lua` e `scripts/beamng_vulkan_vram_fix/modScript.lua` diretamente em:
   ```text
   %LOCALAPPDATA%\BeamNG\BeamNG.drive\current\
   ```
   > **Aviso de atualização:** Se você já havia instalado uma versão anterior diretamente na pasta raiz `%LOCALAPPDATA%\BeamNG\BeamNG.drive\current\lua\ge\extensions\vulkanVramFix.lua`, lembre-se de atualizar ou apagar esse arquivo da raiz — a pasta `lua/` na raiz tem prioridade sobre `mods/`!

### Passo 2 — Instalar a Layer Vulkan C++20 Nativa (Recomendado no Windows)
Adiciona reserva DXGI no WDDM (`SetVideoMemoryReservation`) e telemetria sem travamentos em ~30 µs:

1. Baixe e extraia `beamng_vulkan_vram_native_layer_v2.1.0.zip` na aba [**Releases**](https://github.com/arthurquadro/beamng-vulkan-vram-fix/releases/latest) (ou use a pasta `native/` deste repositório).
2. Execute:
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\install_layer.ps1
   ```
   *(Se estiver na raiz do repositório, use `.\native\install_layer.ps1`.)*

- Instala `VkLayer_beamng_vram_opt.dll` e `VkLayer_beamng_vram_opt.json` em `%LOCALAPPDATA%\BeamNG\BeamNG.drive\current\vk_layer_beamng_vram_opt\` e registra em `HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers` (`DWORD 0`).
- **Não exige privilégios de administrador**, não altera arquivos da Steam e ignora qualquer outro programa além de `BeamNG.drive.x64.exe`.
- Para desativar temporariamente em um teste sem desinstalar: adicione `set DISABLE_VK_LAYER_BEAMNG_VRAM_OPT=1&` nas Opções de Inicialização da Steam.
- Para desinstalar completamente:
  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File .\uninstall_layer.ps1
  ```

### Compilar a DLL C++20 pelo Código-Fonte (Opcional)
Requer MinGW-w64 `g++` (C++20, Win64) no `PATH`:
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\native\build.ps1
```

---

## Variáveis Opcionais da Layer Nativa

| Variável | Padrão | Descrição |
| :--- | :--- | :--- |
| `DISABLE_VK_LAYER_BEAMNG_VRAM_OPT` | não definida | Defina como `1` para ignorar a layer nativa por completo. |
| `BEAMNG_VRAM_RESERVATION_PCT` | `95` | Percentual de `AvailableForReservation` travado via DXGI para o BeamNG (`0` desativa). |
| `BEAMNG_VRAM_BOOST_PRIORITY` | `0` (OFF) | Opcional opt-in (`0.01`–`0.99`): eleva structs existentes `VK_EXT_memory_priority` (`0.49–0.86`) de blocos VMA não-externos em VRAM pura. |
| `BEAMNG_VRAM_BUDGET_CUSHION_MB` | `0` (OFF) | Opcional opt-in (`1`–`2048`): folga fixa em MB no `heapBudget` (nunca reduz abaixo de 75% do heap físico). |

---

## Comandos no Console do Jogo (Opcional)

Abra o console (`~` ou `'`), selecione **BeamNG - Lua / GE** e execute:

| Comando | Função |
| :--- | :--- |
| `vulkanVramFix.status()` | Exibe versão, status da layer nativa (`res`, `vkLocal`, `vkRebar`, `vkSwap`, `cmdPools`, `descPools`, `allocs`), % VMA, VRAM física, SWAP, `$gfx::transientPoolBudgetMB`, streaming de texturas e totais de limpeza. |
| `vulkanVramFix.flushNow()` | Executa uma limpeza imediata dos pools Vulkan na hora. |
| `vulkanVramFix.setBudgetMB(384)` | Ajusta `$gfx::transientPoolBudgetMB` (`128`–`2048` MB; padrão `384`). Útil em GPUs de 12 GB+. |
| `vulkanVramFix.setAutoFlush(false)` | Desativa temporariamente a limpeza automática (`true` para reativar). |

---

## Opcional: Parâmetros de Inicialização na Steam (Windows)

Várias camadas implícitas de terceiros no Vulkan (OBS, Steam Overlay, Steam Fossilize, Epic Online Services, RTSS, AMD Switchable Graphics) podem empilhar sobre o driver e piorar a estabilidade. Você pode desativá-las apenas para o BeamNG em **Steam → BeamNG.drive → Propriedades → Opções de Inicialização** (sem espaço antes de `&`):

```cmd
cmd /c "set DISABLE_VULKAN_OBS_CAPTURE=1& set EOS_OVERLAY_DISABLE_VULKAN_WIN64=1& set DISABLE_VK_LAYER_VALVE_steam_overlay_1=1& set DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1& set DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=1& set DISABLE_RTSS_LAYER=1& %command% -gfx vk"
```

- Remova `set DISABLE_RTSS_LAYER=1&` se quiser manter o overlay do MSI Afterburner / RivaTuner visível na tela.
- `DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=1` só tem efeito em placas AMD e é ignorado com segurança em NVIDIA/Intel.

---

## Observações e Limitações Conhecidas

- A chamada a `Canvas:repaintUIThrottled()` pode causar uma piscada bem rápida (~1 frame) quando uma limpeza de emergência dispara fora de um menu invisível.
- Pela especificação do Vulkan, quando um buffer ou textura já foi despejado na RAM via PCIe (`SWAP`), ele não pode ser migrado de volta para a VRAM sem recarregar. O uso conjunto da `VK_LAYER_BEAMNG_vram_opt` + `vulkanVramFix` evita proativamente esse despejo pelo WDDM.
- Testado no **BeamNG.drive v0.40.6.0**. Atualizações futuras do jogo podem corrigir nativamente a limpeza de pools na engine.

---

## Licença

Licenciado sob a **MIT License** — veja [LICENSE](LICENSE).
