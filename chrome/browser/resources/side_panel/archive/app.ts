// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import 'chrome://resources/cr_elements/cr_action_menu/cr_action_menu.js';
import 'chrome://resources/cr_elements/cr_button/cr_button.js';
import 'chrome://resources/cr_elements/cr_icon_button/cr_icon_button.js';
import 'chrome://resources/cr_elements/icons.html.js';
import '/strings.m.js';

import type {CrActionMenuElement} from 'chrome://resources/cr_elements/cr_action_menu/cr_action_menu.js';
import {loadTimeData} from 'chrome://resources/js/load_time_data.js';
import {CrLitElement} from 'chrome://resources/lit/v3_0/lit.rollup.js';

import {getCss} from './app.css.js';
import {getHtml} from './app.html.js';
import type {AgentEvent, ArchivedPage, BrowserProxy, CaptureStatus, Exchange, VisitedPage} from './archive.mojom-webui.js';
import {AgentEventKind, Arrival, browserProxyFactory, CaptureState, MissReason} from './archive.mojom-webui.js';

// The most rows drawn at once. The panel keeps every exchange the browser
// sends, and draws the latest of those that pass the filter.
const MAX_ROWS = 2000;

export type PanelState = 'none'|'starting'|'archiving'|'paused'|'finishing'|
    'stopped'|'replaying';

export type PanelView = 'requests'|'assistant';

// One page the tab went to -- an address typed, a link followed -- with the
// resources it loaded, as web archiving tools divide a capture.
export interface PageGroup {
  // The page's number; 0 for what was loaded before any page; and below 0
  // for a page of the archive a replay replays.
  key: number;
  // The page as the tab went to it, if it has; and as the archive lists it,
  // replaying.
  page: VisitedPage|null;
  archived: ArchivedPage|null;
  // Whether the page itself passes the filter, by its address or title.
  passes: boolean;
  // Those to draw: the latest of those passing the filter.
  shown: Exchange[];
  // All of the page's exchanges the panel holds, filtered or not.
  count: number;
  bytes: number;
  missing: number;
}

// One entry in the conversation with the assistant.
export interface TranscriptItem {
  kind: 'user'|'assistant'|'tool'|'error';
  text: string;
}

// What a new archive is offered as its name: "Archive" and when it was begun,
// to the minute, which tells one from another and sorts as they were made.
function defaultArchiveName(): string {
  const now = new Date();
  const two = (n: number) => String(n).padStart(2, '0');
  return loadTimeData.getStringF(
      'defaultArchiveName',
      `${now.getFullYear()}-${two(now.getMonth() + 1)}-${two(now.getDate())} ` +
          `${two(now.getHours())}:${two(now.getMinutes())}`);
}

export class ArchiveAppElement extends CrLitElement {
  static get is() {
    return 'archive-app';
  }

  static override get styles() {
    return getCss();
  }

  override render() {
    return getHtml.bind(this)();
  }

  static override get properties() {
    return {
      state_: {type: String, reflect: true},
      directory_: {type: String},
      name_: {type: String},
      naming_: {type: Boolean},
      draftName_: {type: String},
      listing_: {type: Boolean},
      listUrls_: {type: String},
      listName_: {type: String},
      listError_: {type: String},
      signInSites_: {type: Array},
      useSignIns_: {type: Boolean},
      signingIn_: {type: Boolean},
      signInSite_: {type: String},
      signInError_: {type: String},
      signInTab_: {type: Boolean},
      signedIn_: {type: Boolean},
      visitsDone_: {type: Number},
      visitTotal_: {type: Number},
      visiting_: {type: String},
      exchangeCount_: {type: Number},
      bodyBytes_: {type: Number},
      wholeFilesPending_: {type: Number},
      missingCount_: {type: Number},
      momentMs_: {type: Number},
      exchanges_: {type: Array},
      pages_: {type: Array},
      expanded_: {type: Object},
      archivedPages_: {type: Array},
      filter_: {type: String},
      view_: {type: String},
      transcript_: {type: Array},
      agentBusy_: {type: Boolean},
      question_: {type: String},
    };
  }

  protected accessor state_: PanelState = 'none';
  protected accessor directory_: string = '';
  protected accessor name_: string = '';
  // Asking what to call the archive about to be made, and what it is to be
  // called so far.
  protected accessor naming_: boolean = false;
  protected accessor draftName_: string = '';
  // Asking for a list of pages to archive: the list so far, the name of the
  // archive it is to start, and what was wrong with the last one tried.
  protected accessor listing_: boolean = false;
  protected accessor listUrls_: string = '';
  protected accessor listName_: string = '';
  protected accessor listError_: string = '';
  // The sites signed in to for archiving, and whether an archive about to be
  // started is to start signed in to them.
  protected accessor signInSites_: string[] = [];
  protected accessor useSignIns_: boolean = false;
  // Asking which site to sign in to for archiving, the site so far, and what
  // was wrong with the last tried.
  protected accessor signingIn_: boolean = false;
  protected accessor signInSite_: string = '';
  protected accessor signInError_: string = '';
  // The tab is one for signing in to sites for archiving; the capture shown
  // was started signed in.
  private accessor signInTab_: boolean = false;
  private accessor signedIn_: boolean = false;
  // A list of pages being visited: how many are done, of how many, and the
  // one being visited.
  private accessor visitsDone_: number = 0;
  private accessor visitTotal_: number = 0;
  private accessor visiting_: string = '';
  private accessor exchangeCount_: number = 0;
  private accessor bodyBytes_: number = 0;
  private accessor wholeFilesPending_: number = 0;
  private accessor missingCount_: number = 0;
  private accessor momentMs_: number = 0;
  private accessor exchanges_: Exchange[] = [];
  // The pages the tab went to, oldest first.
  private accessor pages_: VisitedPage[] = [];
  // The pages whose exchanges are drawn, by number. The rest are collapsed
  // to a line each.
  private accessor expanded_: Set<number> = new Set();
  protected accessor filter_: string = '';
  protected accessor view_: PanelView = 'requests';
  protected accessor transcript_: TranscriptItem[] = [];
  protected accessor agentBusy_: boolean = false;
  protected accessor question_: string = '';

  private proxy_: BrowserProxy = browserProxyFactory.getInstance();
  private listenerIds_: number[] = [];

  // The capture the list belongs to. A new one starts a new list.
  private captureNumber_: number = 0;
  // The highest exchange index held, so one sent twice is kept once.
  private lastIndex_: number = 0;
  // Exchanges and pages that arrived while the list was being fetched, to
  // add after.
  private pending_: Exchange[]|null = null;
  private pendingPages_: VisitedPage[]|null = null;
  // Counts the fetches begun, so that only the latest is applied.
  private fetches_: number = 0;

  override connectedCallback() {
    super.connectedCallback();
    const router = this.proxy_.callbackRouter;
    this.listenerIds_ = [
      router.onCaptureChanged.addListener(
          (status: CaptureStatus) => this.onCaptureChanged_(status)),
      router.onExchangeRecorded.addListener(
          (exchange: Exchange) => this.onExchangeRecorded_(exchange)),
      router.onPageVisited.addListener(
          (page: VisitedPage) => this.onPageVisited_(page)),
      router.onAgentEvent.addListener(
          (event: AgentEvent) => this.onAgentEvent_(event)),
    ];
    this.fetchCapture_();
    this.proxy_.handler.showUI();
  }

  override disconnectedCallback() {
    super.disconnectedCallback();
    for (const id of this.listenerIds_) {
      this.proxy_.callbackRouter.removeListener(id);
    }
    this.listenerIds_ = [];
  }

  // Replaying, the pages the archive holds, and which archive they are of.
  private accessor archivedPages_: ArchivedPage[] = [];
  private archivedPagesOf_: string = '';

  private async fetchArchivedPages_(archive: string) {
    this.archivedPagesOf_ = archive;
    const {pages} = await this.proxy_.handler.getArchivedPages();
    if (this.archivedPagesOf_ !== archive) {
      return;
    }
    this.archivedPages_ = pages;
    if (!pages.length) {
      // Asked before the replay had begun: asked again when it has.
      this.archivedPagesOf_ = '';
    }
  }

  private async fetchCapture_() {
    // A capture starting changes twice in quick succession -- the tab's
    // contents are replaced, then its files open -- and each change fetches.
    // Only the latest fetch is applied: what an earlier one was told, the
    // later is told too, and what came meanwhile it holds until it is
    // answered.
    const fetch = ++this.fetches_;
    this.pending_ = [];
    this.pendingPages_ = [];
    const {status, exchanges, pages} = await this.proxy_.handler.getCapture();
    if (fetch !== this.fetches_) {
      return;
    }
    const pending = this.pending_ || [];
    const pendingPages = this.pendingPages_ || [];
    this.pending_ = null;
    this.pendingPages_ = null;
    this.applyStatus_(status);
    if (status.state === CaptureState.kNotArchiving) {
      return;
    }
    if (status.captureNumber !== this.captureNumber_) {
      this.expanded_ = new Set();
    }
    this.captureNumber_ = status.captureNumber;
    this.exchanges_ = exchanges;
    this.pages_ = pages;
    this.lastIndex_ = exchanges.length ?
        exchanges[exchanges.length - 1]!.index : 0;
    for (const exchange of pending) {
      this.onExchangeRecorded_(exchange);
    }
    for (const page of pendingPages) {
      this.onPageVisited_(page);
    }
  }

  private onCaptureChanged_(status: CaptureStatus) {
    if (status.state !== CaptureState.kNotArchiving &&
        status.captureNumber !== this.captureNumber_) {
      // A capture this list is not of: start over with what it holds.
      this.fetchCapture_();
      return;
    }
    this.applyStatus_(status);
  }

  private applyStatus_(status: CaptureStatus) {
    if (status.state === CaptureState.kNotArchiving) {
      if (this.state_ === 'replaying') {
        // The tab went live, and what it replayed went with the replay.
        this.clear_();
        return;
      }
      // A capture that stopped leaves its list, directory and totals to show
      // -- the directory where it was saved, renamed for its name if it had
      // one.
      this.state_ = this.captureNumber_ ? 'stopped' : 'none';
      if (this.captureNumber_ && status.directory) {
        this.directory_ = status.directory;
      }
      // Before archiving, the name the capture is to have; after, the one it
      // was saved under, which renaming changes.
      this.name_ = status.name;
      this.signInTab_ = status.signInTab;
      return;
    }
    switch (status.state) {
      case CaptureState.kReplaying:
        this.state_ = 'replaying';
        if (status.directory && status.directory !== this.archivedPagesOf_) {
          this.fetchArchivedPages_(status.directory);
        }
        break;
      case CaptureState.kArchiving:
        this.state_ = 'archiving';
        break;
      case CaptureState.kPaused:
        this.state_ = 'paused';
        break;
      case CaptureState.kFinishing:
        this.state_ = 'finishing';
        break;
      default:
        this.state_ = 'starting';
    }
    if (status.directory) {
      this.directory_ = status.directory;
    }
    this.name_ = status.name;
    this.signInTab_ = false;
    this.signedIn_ = status.signedIn;
    this.visitsDone_ = status.visitsDone;
    this.visitTotal_ = status.visitTotal;
    this.visiting_ = status.visiting;
    this.exchangeCount_ = status.exchangeCount;
    this.bodyBytes_ = status.bodyBytes;
    this.wholeFilesPending_ = status.wholeFilesPending;
    this.missingCount_ = status.missingCount;
    this.momentMs_ = status.momentMs;
  }

  private clear_() {
    this.state_ = 'none';
    this.captureNumber_ = 0;
    this.directory_ = '';
    this.name_ = '';
    this.exchangeCount_ = 0;
    this.bodyBytes_ = 0;
    this.missingCount_ = 0;
    this.momentMs_ = 0;
    this.exchanges_ = [];
    this.pages_ = [];
    this.expanded_ = new Set();
    this.lastIndex_ = 0;
    this.archivedPages_ = [];
    this.archivedPagesOf_ = '';
  }

  private onPageVisited_(page: VisitedPage) {
    if (this.pendingPages_) {
      this.pendingPages_.push(page);
      return;
    }
    const at = this.pages_.findIndex(held => held.number === page.number);
    this.pages_ = at < 0 ? [...this.pages_, page] :
                           this.pages_.map((held, i) => i === at ? page : held);
  }

  private onExchangeRecorded_(exchange: Exchange) {
    if (this.pending_) {
      this.pending_.push(exchange);
      return;
    }
    if (exchange.index <= this.lastIndex_) {
      return;
    }
    this.lastIndex_ = exchange.index;
    this.exchangeCount_ = Math.max(this.exchangeCount_, exchange.index);
    this.bodyBytes_ += exchange.bodyBytes;
    if (exchange.missing) {
      ++this.missingCount_;
    }
    const table = this.shadowRoot?.querySelector<HTMLElement>('#table');
    const atBottom = !table ||
        table.scrollTop + table.clientHeight >= table.scrollHeight - 4;
    this.exchanges_ = [...this.exchanges_, exchange];
    if (atBottom) {
      this.updateComplete.then(() => {
        if (table) {
          table.scrollTop = table.scrollHeight;
        }
      });
    }
  }

  // Recording begins by asking what to call the archive, offering a name it
  // can keep, as Webrecorder's tools begin a new archive. Pressed again while
  // asking, it records under the name as it stands.
  protected async onRecordClick_() {
    if (this.naming_) {
      this.onNamingStartClick_();
      return;
    }
    this.listing_ = false;
    this.signingIn_ = false;
    this.draftName_ = defaultArchiveName();
    this.naming_ = true;
    this.refreshSignInSites_();
    await this.updateComplete;
    const input = this.shadowRoot.querySelector<HTMLInputElement>('#draftName');
    input?.focus();
    input?.select();
  }

  protected onDraftInput_(e: Event) {
    this.draftName_ = (e.target as HTMLInputElement).value;
  }

  protected onDraftKeydown_(e: KeyboardEvent) {
    if (e.key === 'Enter') {
      this.onNamingStartClick_();
    } else if (e.key === 'Escape') {
      this.onNamingCancelClick_();
    }
  }

  protected onNamingStartClick_() {
    this.naming_ = false;
    this.proxy_.handler.startArchiving(
        this.draftName_.trim(),
        this.useSignIns_ && this.signInSites_.length > 0);
  }

  protected onNamingCancelClick_() {
    this.naming_ = false;
  }

  // Archiving a list: the pages to visit, one address to a line, and -- for
  // a new archive -- what to call it. Added to the archive being made, if one
  // is.
  protected async onListClick_() {
    this.menu_()?.close();
    this.naming_ = false;
    this.signingIn_ = false;
    this.listError_ = '';
    this.listName_ = defaultArchiveName();
    this.listing_ = true;
    this.refreshSignInSites_();
    await this.updateComplete;
    this.shadowRoot.querySelector<HTMLTextAreaElement>('#listUrls')?.focus();
  }

  protected onListUrlsInput_(e: Event) {
    this.listUrls_ = (e.target as HTMLTextAreaElement).value;
  }

  protected onListNameInput_(e: Event) {
    this.listName_ = (e.target as HTMLInputElement).value;
  }

  // Ctrl+Enter starts, from either field; Enter alone is a new line in the
  // list. Escape cancels.
  protected onListKeydown_(e: KeyboardEvent) {
    const target = e.target as HTMLElement;
    if (e.key === 'Enter' && (e.ctrlKey || target.id === 'listName')) {
      e.preventDefault();
      this.onListStartClick_();
    } else if (e.key === 'Escape') {
      this.onListCancelClick_();
    }
  }

  protected async onListStartClick_() {
    const {accepted} = await this.proxy_.handler.archiveUrls(
        this.listName_.trim(), this.listUrls_,
        this.useSignIns_ && this.signInSites_.length > 0);
    if (!accepted) {
      this.listError_ = loadTimeData.getString('noAddresses');
      return;
    }
    this.listing_ = false;
    this.listUrls_ = '';
    this.listError_ = '';
  }

  protected onListCancelClick_() {
    this.listing_ = false;
    this.listError_ = '';
  }

  protected listMenuText_(): string {
    return loadTimeData.getString(
        this.isCapturing_() ? 'addPagesMenu' : 'archiveListMenu');
  }

  protected listPromptText_(): string {
    return loadTimeData.getString(
        this.isCapturing_() ? 'addPagesPrompt' : 'archiveListPrompt');
  }

  // How far a list of pages has got, while the archive it is visited into is
  // being made.
  protected visitText_(): string {
    if (!this.visitTotal_ || !this.isCapturing_()) {
      return '';
    }
    if (this.visiting_) {
      let host = this.visiting_;
      try {
        host = new URL(this.visiting_).host;
      } catch (e) {
        // Shown as it is.
      }
      return loadTimeData.getStringF(
          'visitingPage', this.visitsDone_ + 1, this.visitTotal_, host);
    }
    return loadTimeData.getStringF(
        'pagesVisited', this.visitsDone_, this.visitTotal_);
  }

  // Signing in for archiving: which site, then a tab of its own to sign in to
  // it in.
  protected async onSignInClick_() {
    this.menu_()?.close();
    this.naming_ = false;
    this.listing_ = false;
    this.signInError_ = '';
    this.signingIn_ = true;
    await this.updateComplete;
    this.shadowRoot.querySelector<HTMLInputElement>('#signInSite')?.focus();
  }

  protected onSignInSiteInput_(e: Event) {
    this.signInSite_ = (e.target as HTMLInputElement).value;
  }

  protected onSignInKeydown_(e: KeyboardEvent) {
    if (e.key === 'Enter') {
      this.onSignInOpenClick_();
    } else if (e.key === 'Escape') {
      this.onSignInCancelClick_();
    }
  }

  protected async onSignInOpenClick_() {
    const {opened} =
        await this.proxy_.handler.openSignInTab(this.signInSite_.trim());
    if (!opened) {
      this.signInError_ = loadTimeData.getString('noSite');
      return;
    }
    this.signingIn_ = false;
    this.signInSite_ = '';
    this.signInError_ = '';
  }

  protected onSignInCancelClick_() {
    this.signingIn_ = false;
    this.signInError_ = '';
  }

  protected async onClearSignInsClick_() {
    this.menu_()?.close();
    await this.proxy_.handler.clearSignIns();
    this.signInSites_ = [];
    this.useSignIns_ = false;
  }

  protected onUseSignInsChange_(e: Event) {
    this.useSignIns_ = (e.target as HTMLInputElement).checked;
  }

  private async refreshSignInSites_() {
    const {sites} = await this.proxy_.handler.getSignInSites();
    this.signInSites_ = sites;
  }

  protected signInChoiceText_(): string {
    const shown = this.signInSites_.slice(0, 3).join(', ') +
        (this.signInSites_.length > 3 ? ', …' : '');
    return loadTimeData.getStringF('startSignedIn', shown);
  }

  protected showSignedIn_(): boolean {
    return this.signedIn_ && this.hasCapture_();
  }

  protected hintText_(): string {
    return loadTimeData.getString(
        this.signInTab_ ? 'signInTabHint' : 'notArchivingHint');
  }

  protected onMenuClick_(e: Event) {
    this.refreshSignInSites_();
    this.menu_()?.showAt(e.target as HTMLElement);
  }

  private menu_(): CrActionMenuElement|null {
    return this.shadowRoot.querySelector<CrActionMenuElement>('#menu');
  }

  // A capture, running or saved, whose name the panel shows and can change.
  protected hasCapture_(): boolean {
    return this.state_ === 'starting' || this.state_ === 'archiving' ||
        this.state_ === 'paused' || this.state_ === 'finishing' ||
        this.state_ === 'stopped';
  }

  protected canRename_(): boolean {
    return this.hasCapture_();
  }

  protected async onRenameClick_() {
    this.menu_()?.close();
    await this.updateComplete;
    const input = this.shadowRoot.querySelector<HTMLInputElement>('#name');
    input?.focus();
    input?.select();
  }

  protected showFolderText_(): string {
    return loadTimeData.getString(
        this.isReplaying_() ? 'showArchive' : 'showFolder');
  }

  protected onStopClick_() {
    this.proxy_.handler.stopArchiving();
  }

  protected onPauseClick_() {
    this.proxy_.handler.setArchivingPaused(true);
  }

  protected onResumeClick_() {
    this.proxy_.handler.setArchivingPaused(false);
  }

  // Named once the name is settled -- on Enter, or on leaving the field --
  // rather than at each key, since the name is the archive's and is shown
  // back as it was taken.
  protected onNameChange_(e: Event) {
    const input = e.target as HTMLInputElement;
    const name = input.value.trim();
    input.value = name;
    this.name_ = name;
    this.proxy_.handler.setArchiveName(name);
  }

  protected onNameKeydown_(e: KeyboardEvent) {
    const input = e.target as HTMLInputElement;
    if (e.key === 'Enter') {
      input.blur();
    } else if (e.key === 'Escape') {
      input.value = this.name_;
      input.blur();
    }
  }

  // What the archive is called until it is given a name: what its directory
  // is called, or before there is one, an invitation to name it.
  protected namePlaceholder_(): string {
    return this.directory_.split(/[\\/]/).pop() ||
        loadTimeData.getString('archiveNamePlaceholder');
  }

  protected onShowFolderClick_() {
    this.menu_()?.close();
    this.proxy_.handler.showDirectory();
  }

  protected onOpenArchiveClick_() {
    this.menu_()?.close();
    this.proxy_.handler.openArchive();
  }

  protected onGoLiveClick_() {
    this.proxy_.handler.goLive();
  }

  // A page of the archive a replay replays opens there -- the list staying as
  // it is, to open the next from; its arrow shows what it asked for. Any
  // other page shows or hides what it loaded.
  protected onPageClick_(e: Event) {
    const target = e.currentTarget as HTMLElement;
    const url = target.dataset['url'];
    if (url) {
      this.proxy_.handler.openArchivedPage(
          url, target.dataset['document'] || '',
          target.dataset['scheme'] || '');
      return;
    }
    this.toggleExpanded_(Number(target.dataset['key']));
  }

  protected onChevronClick_(e: Event) {
    e.stopPropagation();
    this.toggleExpanded_(
        Number((e.currentTarget as HTMLElement).dataset['key']));
  }

  private toggleExpanded_(key: number) {
    const expanded = new Set(this.expanded_);
    if (!expanded.delete(key)) {
      expanded.add(key);
    }
    this.expanded_ = expanded;
  }

  protected onPageKeydown_(e: KeyboardEvent) {
    if (e.key === 'Enter' || e.key === ' ') {
      e.preventDefault();
      this.onPageClick_(e);
    }
  }

  protected onShowRequestsClick_() {
    this.view_ = 'requests';
  }

  protected onShowAssistantClick_() {
    this.view_ = 'assistant';
    this.updateComplete.then(() => {
      this.shadowRoot?.querySelector<HTMLElement>('#question')?.focus();
    });
  }

  protected onQuestionInput_(e: Event) {
    this.question_ = (e.target as HTMLTextAreaElement).value;
  }

  protected onQuestionKeydown_(e: KeyboardEvent) {
    if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) {
      e.preventDefault();
      this.onAskClick_();
    }
  }

  protected onAskClick_() {
    const question = this.question_.trim();
    if (!question || this.agentBusy_) {
      return;
    }
    this.question_ = '';
    this.agentBusy_ = true;
    this.addToTranscript_({kind: 'user', text: question});
    this.proxy_.handler.askAgent(question);
  }

  protected onStopAgentClick_() {
    this.proxy_.handler.stopAgent();
  }

  private onAgentEvent_(event: AgentEvent) {
    switch (event.kind) {
      case AgentEventKind.kText: {
        const last = this.transcript_[this.transcript_.length - 1];
        if (last && last.kind === 'assistant') {
          // The answer streams in; it is one entry however many pieces.
          this.transcript_ = [
            ...this.transcript_.slice(0, -1),
            {kind: 'assistant', text: last.text + event.text},
          ];
          this.scrollTranscript_();
        } else {
          this.addToTranscript_({kind: 'assistant', text: event.text});
        }
        break;
      }
      case AgentEventKind.kToolCall:
        this.addToTranscript_({kind: 'tool', text: event.text});
        break;
      case AgentEventKind.kIdle:
        this.agentBusy_ = false;
        break;
      case AgentEventKind.kError:
        this.addToTranscript_({kind: 'error', text: event.text});
        break;
    }
  }

  private addToTranscript_(item: TranscriptItem) {
    this.transcript_ = [...this.transcript_, item];
    this.scrollTranscript_();
  }

  // Keeps the latest of the conversation in view, unless the user has
  // scrolled back from it.
  private scrollTranscript_() {
    const transcript =
        this.shadowRoot?.querySelector<HTMLElement>('#transcript');
    if (transcript &&
        transcript.scrollTop + transcript.clientHeight <
            transcript.scrollHeight - 24) {
      return;
    }
    this.updateComplete.then(() => {
      const scroller =
          this.shadowRoot?.querySelector<HTMLElement>('#transcript');
      if (scroller) {
        scroller.scrollTop = scroller.scrollHeight;
      }
    });
  }

  protected onFilterInput_(e: Event) {
    this.filter_ = (e.target as HTMLInputElement).value;
  }

  protected stateText_(): string {
    switch (this.state_) {
      case 'starting':
        return loadTimeData.getString('starting');
      case 'archiving':
        return loadTimeData.getString('archiving');
      case 'paused':
        return loadTimeData.getString('paused');
      case 'finishing':
        return loadTimeData.getStringF(
            'finishing', this.wholeFilesPending_.toLocaleString());
      case 'stopped':
        return loadTimeData.getString('stopped');
      case 'replaying':
        return this.momentMs_ ?
            loadTimeData.getStringF(
                'replayingAsOf', new Date(this.momentMs_).toLocaleString()) :
            loadTimeData.getString('replaying');
      default:
        return loadTimeData.getString(
            this.signInTab_ ? 'signInTabState' : 'notArchiving');
    }
  }

  protected isCapturing_(): boolean {
    return this.state_ === 'starting' || this.state_ === 'archiving' ||
        this.state_ === 'paused' || this.state_ === 'finishing';
  }

  // Stopped, and waiting for whole files: it can be stopped again, to save
  // now, but not paused or resumed.
  protected isFinishing_(): boolean {
    return this.state_ === 'finishing';
  }

  protected isPaused_(): boolean {
    return this.state_ === 'paused';
  }

  protected isReplaying_(): boolean {
    return this.state_ === 'replaying';
  }

  protected filterPlaceholder_(): string {
    return loadTimeData.getString(
        this.isReplaying_() ? 'replayFilter' : 'filter');
  }

  protected totalsText_(): string {
    if (this.isReplaying_()) {
      return loadTimeData.getStringF(
          'replayTotals', this.exchangeCount_.toLocaleString(),
          this.missingCount_.toLocaleString(), formatBytes(this.bodyBytes_));
    }
    return loadTimeData.getStringF(
        'totals', this.exchangeCount_.toLocaleString(),
        formatBytes(this.bodyBytes_));
  }

  private filterTerms_(): string[] {
    return this.filter_.trim().toLowerCase().split(/\s+/).filter(
        term => term.length > 0);
  }

  private matches_(exchange: Exchange, terms: string[]): boolean {
    const text =
        `${exchange.method} ${exchange.statusCode} ${exchange.mimeType} ${
            exchange.destination} ${exchange.missing ? 'missing' : ''} ${
            this.missFilterWords_(exchange)} ${exchange.error} ${
            exchange.capturedUrl ? 'closest' : ''} ${exchange.url}`
            .toLowerCase();
    return terms.every(term => text.includes(term));
  }

  // The exchanges, under the pages they were loaded for (see pageOf()).
  // Filtering keeps the pages with exchanges that pass it, showing those; a
  // page that passes it itself, by its address or title, shows all of its
  // own.
  protected groups_(): PageGroup[] {
    const terms = this.filterTerms_();
    const pages =
        [...this.pages_].sort((a, b) => a.committedMs - b.committedMs);
    const origins = pages.map(page => originOf(page.url));
    const passes = (url: string, title: string) => terms.length > 0 &&
        terms.every(term => `${url} ${title}`.toLowerCase().includes(term));
    const groups: PageGroup[] =
        [null, ...pages].map(page => ({
                               key: page ? page.number : 0,
                               page,
                               archived: null,
                               passes: !!page && passes(page.url, page.title),
                               shown: [],
                               count: 0,
                               bytes: 0,
                               missing: 0,
                             }));
    const pagePasses = groups.map(group => group.passes);
    for (const exchange of this.exchanges_) {
      const at = pageOf(pages, origins, exchange) + 1;
      const group = groups[at]!;
      ++group.count;
      group.bytes += exchange.bodyBytes;
      if (exchange.missing) {
        ++group.missing;
      }
      if (pagePasses[at] || this.matches_(exchange, terms)) {
        group.shown.push(exchange);
      }
    }
    const listed = this.isReplaying_() && this.archivedPages_.length > 0 ?
        this.withArchivedPages_(groups, passes) :
        groups;
    return listed
        .filter(
            group => terms.length > 0 ?
                group.passes || group.shown.length > 0 :
                group.page || group.archived || group.count > 0)
        .map(group => ({...group, shown: group.shown.slice(-MAX_ROWS)}));
  }

  // Replaying, every page the archive holds, in its order, whether the tab
  // has gone to it or not -- each with what the tab asked for there, if it
  // has -- then the pages the tab went to that the archive does not list.
  private withArchivedPages_(
      groups: PageGroup[],
      passes: (url: string, title: string) => boolean): PageGroup[] {
    const used = new Set<PageGroup>();
    const archived = this.archivedPages_.map((page, i): PageGroup => {
      const visits = groups.filter(
          group => group.page && !used.has(group) &&
              isOrAddsTo(group.page.url, page.url));
      visits.forEach(visit => used.add(visit));
      return {
        key: -(i + 1),
        page: visits.length ? visits[visits.length - 1]!.page : null,
        archived: page,
        passes:
            passes(page.url, page.title) || visits.some(visit => visit.passes),
        shown: visits.flatMap(visit => visit.shown),
        count: visits.reduce((sum, visit) => sum + visit.count, 0),
        bytes: visits.reduce((sum, visit) => sum + visit.bytes, 0),
        missing: visits.reduce((sum, visit) => sum + visit.missing, 0),
      };
    });
    return [...archived, ...groups.filter(group => !used.has(group))];
  }

  // Whether the list is in pages at all: a tab that has gone to none has its
  // exchanges listed as they are.
  protected hasPages_(): boolean {
    return this.pages_.length > 0 ||
        (this.isReplaying_() && this.archivedPages_.length > 0);
  }

  // The page the tab is on: the one it went to last.
  protected isCurrent_(group: PageGroup): boolean {
    const last = this.pages_.reduce<VisitedPage|null>(
        (latest, page) =>
            !latest || page.number > latest.number ? page : latest,
        null);
    return !!last && !!group.page && group.page.number === last.number;
  }

  // The group's exchanges to draw: none while it is collapsed, and all of
  // them when the list is not in pages.
  protected rowsOf_(group: PageGroup): Exchange[] {
    return !this.hasPages_() || this.isExpanded_(group) ? group.shown : [];
  }

  protected chevron_(group: PageGroup): string {
    return this.isExpanded_(group) ? '▾' : '▸';
  }

  protected isExpanded_(group: PageGroup): boolean {
    return this.filterTerms_().length > 0 || this.expanded_.has(group.key);
  }

  // The page's title, or where it has none, its address.
  protected pageName_(group: PageGroup): string {
    if (group.archived) {
      return group.archived.title || this.urlText_(group.archived);
    }
    if (!group.page) {
      return loadTimeData.getString('noPage');
    }
    return group.page.title || this.urlText_(group.page);
  }

  protected pageUrlText_(group: PageGroup): string {
    if (group.archived) {
      return group.archived.title ? this.urlText_(group.archived) : '';
    }
    return group.page && group.page.title ? this.urlText_(group.page) : '';
  }

  protected pageTotals_(group: PageGroup): string {
    if (group.archived && !group.page) {
      return loadTimeData.getString('notOpened');
    }
    if (this.isReplaying_()) {
      return loadTimeData.getStringF(
          'pageReplayTotals', group.count.toLocaleString(),
          group.missing.toLocaleString(), formatBytes(group.bytes));
    }
    return loadTimeData.getStringF(
        'pageTotals', group.count.toLocaleString(), formatBytes(group.bytes));
  }

  // Whether `exchange` is the page itself rather than one of its resources:
  // a request for the address it went to, or one it was redirected from.
  protected isPageItself_(group: PageGroup, exchange: Exchange): boolean {
    return !!group.page && group.page.addresses.includes(exchange.url);
  }

  protected pageTooltip_(group: PageGroup): string {
    if (group.archived) {
      const lines = [loadTimeData.getString('openPage'), group.archived.url];
      if (group.archived.capturedMs) {
        lines.push(loadTimeData.getStringF(
            'pageArchivedAt',
            new Date(group.archived.capturedMs).toLocaleString()));
      }
      return lines.join('\n');
    }
    if (!group.page) {
      return '';
    }
    const lines = [
      group.page.url,
      new Date(group.page.startMs).toLocaleTimeString(),
    ];
    if (group.page.errorPage) {
      lines.push(loadTimeData.getString('errorPage'));
    }
    return lines.join('\n');
  }

  // How the page was arrived at, in a word; empty when that says nothing.
  protected arrivalText_(group: PageGroup): string {
    switch (group.page?.arrival) {
      case Arrival.kTyped:
        return loadTimeData.getString('arrivalTyped');
      case Arrival.kLink:
        return loadTimeData.getString('arrivalLink');
      case Arrival.kForm:
        return loadTimeData.getString('arrivalForm');
      case Arrival.kReload:
        return loadTimeData.getString('arrivalReload');
      case Arrival.kBackForward:
        return loadTimeData.getString('arrivalBackForward');
      case Arrival.kBookmark:
        return loadTimeData.getString('arrivalBookmark');
      case Arrival.kRedirect:
        return loadTimeData.getString('arrivalRedirect');
      case Arrival.kStart:
        return loadTimeData.getString('arrivalStart');
      default:
        return '';
    }
  }

  // Exchanges recorded before the oldest the panel holds.
  protected olderNotShown_(): number {
    const first = this.exchanges_[0];
    return first ? first.index - 1 : 0;
  }

  protected statusText_(exchange: Exchange): string {
    if (exchange.missing) {
      return loadTimeData.getString('missingStatus');
    }
    if (exchange.error) {
      return '✕';
    }
    return exchange.statusCode ? String(exchange.statusCode) : '—';
  }

  protected statusTitle_(exchange: Exchange): string {
    if (exchange.missing) {
      return loadTimeData.getString('missing');
    }
    if (exchange.error) {
      return loadTimeData.getStringF('failed', exchange.error);
    }
    return exchange.statusCode ? '' : loadTimeData.getString('requestOnly');
  }

  // The media subtype; for a request nothing answered, what it was wanted for.
  protected typeText_(exchange: Exchange): string {
    if (!exchange.mimeType) {
      return exchange.destination || '—';
    }
    const subtype = exchange.mimeType.split('/')[1] || exchange.mimeType;
    return subtype.replace(/^x-/, '').replace(/\+.*$/, '');
  }

  protected sizeText_(exchange: Exchange): string {
    if (exchange.missing) {
      return this.missText_(exchange) || '—';
    }
    if (exchange.error) {
      return '—';
    }
    return (exchange.truncated ? '⚠ ' : '') + formatBytes(exchange.bodyBytes);
  }

  protected answeredByTitle_(exchange: Exchange): string {
    return loadTimeData.getStringF('answeredBy', exchange.capturedUrl);
  }

  protected sizeTitle_(exchange: Exchange): string {
    if (exchange.missing) {
      return this.missTitle_(exchange);
    }
    return exchange.truncated ? loadTimeData.getString('truncated') : '';
  }

  // Why a request the archive held nothing for missed, in a word or two;
  // empty when that is not known.
  private missText_(exchange: Exchange): string {
    switch (exchange.missReason) {
      case MissReason.kHostNotCaptured:
        return loadTimeData.getString('missHostShort');
      case MissReason.kPathNotCaptured:
        return loadTimeData.getString('missPathShort');
      case MissReason.kOtherQuery:
        return loadTimeData.getString('missQueryShort');
      case MissReason.kOtherMethod:
        return loadTimeData.getString('missMethodShort');
      case MissReason.kRangeNotHeld:
        return loadTimeData.getString('missRangeShort');
      case MissReason.kUnreadable:
        return loadTimeData.getString('missUnreadableShort');
      default:
        return '';
    }
  }

  // Why it missed, in full, and when the capture that came nearest was made.
  private missTitle_(exchange: Exchange): string {
    let why = '';
    switch (exchange.missReason) {
      case MissReason.kHostNotCaptured:
        why = loadTimeData.getString('missHost');
        break;
      case MissReason.kPathNotCaptured:
        why = loadTimeData.getString('missPath');
        break;
      case MissReason.kOtherQuery:
        why = loadTimeData.getStringF('missQuery', exchange.nearestUrl);
        break;
      case MissReason.kOtherMethod:
        why = loadTimeData.getStringF(
            'missMethod', exchange.nearestMethod, exchange.nearestUrl);
        break;
      case MissReason.kRangeNotHeld:
        why = loadTimeData.getString('missRange');
        break;
      case MissReason.kUnreadable:
        why = loadTimeData.getString(
            exchange.nearestUrl ? 'missUnreadable' : 'archiveUnreadable');
        break;
      default:
        return loadTimeData.getString('missing');
    }
    if (exchange.nearestCapturedMs) {
      why += '\n' +
          loadTimeData.getStringF(
              'capturedAt',
              new Date(exchange.nearestCapturedMs).toLocaleString());
    }
    return why;
  }

  // What the filter finds a miss by: its label, and "never" for both kinds
  // of never captured.
  private missFilterWords_(exchange: Exchange): string {
    if (!exchange.missing) {
      return '';
    }
    const never = exchange.missReason === MissReason.kHostNotCaptured ||
        exchange.missReason === MissReason.kPathNotCaptured;
    return `${this.missText_(exchange)} ${
        never ? loadTimeData.getString('missPathShort') : ''}`;
  }

  // The URL without its scheme, which says little and takes room.
  protected urlText_(item: {url: string}): string {
    return item.url.replace(/^https?:\/\//, '');
  }

  protected rowTitle_(exchange: Exchange): string {
    const lines = [
      `${exchange.method} ${exchange.url}`,
      new Date(exchange.timeMs).toLocaleTimeString(),
    ];
    if (exchange.missing) {
      lines.push(this.missTitle_(exchange));
    }
    if (exchange.capturedUrl) {
      lines.push(this.answeredByTitle_(exchange));
    }
    if (exchange.capturedMs) {
      lines.push(loadTimeData.getStringF(
          'capturedAt', new Date(exchange.capturedMs).toLocaleString()));
    }
    return lines.join('\n');
  }

  protected isError_(exchange: Exchange): boolean {
    return exchange.missing || !!exchange.error || exchange.statusCode === 0 ||
        exchange.statusCode >= 400;
  }
}

// The index in `pages`, in the order they were committed to, of the page
// `exchange` was loaded for; -1 for none. `origins` are the pages' origins.
//
// What the tab asks for is the latest committed page's, except that a
// navigation's own requests -- those for the addresses it went through -- are
// its page's from when it began. Until it commits, the page before is still
// running, and what else is asked for is that page's. It goes on for a while
// after, too: finishing what it began, sending what it sends as it unloads,
// and its service worker fetching what it means to keep. But each of those
// asks as the page it is for, and where the exchange says so, and that is an
// earlier page's origin rather than this one's, it is the latest page of that
// origin's.
function pageOf(
    pages: VisitedPage[], origins: string[], exchange: Exchange): number {
  let low = 0;
  let high = pages.length;
  while (low < high) {
    const middle = (low + high) >> 1;
    if (pages[middle]!.committedMs <= exchange.timeMs) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  const next = pages[low];
  if (next && next.startMs <= exchange.timeMs &&
      next.addresses.includes(exchange.url)) {
    return low;
  }
  const at = low - 1;
  const context = exchange.browsingContext;
  if (at < 0 || !context || origins[at] === context) {
    return at;
  }
  for (let earlier = at - 1; earlier >= 0; --earlier) {
    if (origins[earlier] === context) {
      return earlier;
    }
  }
  return at;
}

// The origin of `url`, serialized as the network service serializes one.
// Whether `visited` is `page`, or `page` with parameters added: a page that
// adds to its own address and reloads -- YouTube re-rendering in the theme the
// browser prefers -- is still the page it reloaded.
function isOrAddsTo(visited: string, page: string): boolean {
  let a: URL;
  let b: URL;
  try {
    a = new URL(visited);
    b = new URL(page);
  } catch (e) {
    return false;
  }
  if (a.origin !== b.origin || a.pathname !== b.pathname) {
    return false;
  }
  for (const [name, value] of b.searchParams) {
    if (!a.searchParams.getAll(name).includes(value)) {
      return false;
    }
  }
  return true;
}

function originOf(url: string): string {
  try {
    return new URL(url).origin;
  } catch {
    return '';
  }
}

function formatBytes(bytes: number): string {
  if (bytes < 1024) {
    return `${bytes} B`;
  }
  const units = ['KB', 'MB', 'GB'];
  let value = bytes / 1024;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    ++unit;
  }
  return `${value < 10 ? value.toFixed(1) : Math.round(value)} ${units[unit]}`;
}

declare global {
  interface HTMLElementTagNameMap {
    'archive-app': ArchiveAppElement;
  }
}

customElements.define(ArchiveAppElement.is, ArchiveAppElement);
