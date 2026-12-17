// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

import {loadTimeData} from 'chrome://resources/js/load_time_data.js';
import {html} from 'chrome://resources/lit/v3_0/lit.rollup.js';

import type {ArchiveAppElement} from './app.js';

export function getHtml(this: ArchiveAppElement) {
  // clang-format off
  return html`<!--_html_template_start_-->
<div id="summary">
  <div id="topline">
    <div id="state">
      <span id="dot"></span>${this.stateText_()}
    </div>
    <div id="controls">
      ${this.isReplaying_() ? html`
        <cr-button class="action-button" title="$i18n{goLiveTooltip}"
            @click="${this.onGoLiveClick_}">
          $i18n{goLive}
        </cr-button>
      ` : html`
        <!-- The icons are DevTools' (front_end/Images/src): record-start,
             record-stop, pause and resume, as its recording panels use
             them. -->
        ${this.isCapturing_() ? html`
          <button class="transport" id="stop" title="$i18n{stopArchiving}"
              aria-label="$i18n{stopArchiving}" @click="${this.onStopClick_}">
            <svg viewBox="0 0 20 20" aria-hidden="true">
              <path fill-rule="evenodd" clip-rule="evenodd"
                  d="M10 16C13.3137 16 16 13.3137 16 10C16 6.68629 13.3137 4 10 4C6.68629 4 4 6.68629 4 10C4 13.3137 6.68629 16 10 16ZM10 17.5C14.1421 17.5 17.5 14.1421 17.5 10C17.5 5.85786 14.1421 2.5 10 2.5C5.85786 2.5 2.5 5.85786 2.5 10C2.5 14.1421 5.85786 17.5 10 17.5Z">
              </path>
              <rect x="7" y="7" width="6" height="6"></rect>
            </svg>
          </button>
          ${this.isPaused_() ? html`
            <button class="transport" id="resume" title="$i18n{resumeArchiving}"
                aria-label="$i18n{resumeArchiving}"
                @click="${this.onResumeClick_}">
              <svg viewBox="0 0 20 20" aria-hidden="true">
                <path
                    d="M5 15V5h1.5v10H5Zm3 0 8-5-8-5v10Zm1.5-2.708V7.708L13.167 10 9.5 12.292Z">
                </path>
              </svg>
            </button>
          ` : html`
            <button class="transport" id="pause" title="$i18n{pauseArchiving}"
                aria-label="$i18n{pauseArchiving}"
                ?disabled="${this.isFinishing_()}"
                @click="${this.onPauseClick_}">
              <svg viewBox="0 0 20 20" aria-hidden="true">
                <path
                    d="M11 16V4h5v12h-5Zm-7 0V4h5v12H4Zm8.5-1.5h2v-9h-2v9Zm-7 0h2v-9h-2v9Z">
                </path>
              </svg>
            </button>
          `}
        ` : html`
          <button class="transport" id="record" title="$i18n{startArchiving}"
              aria-label="$i18n{startArchiving}"
              @click="${this.onRecordClick_}">
            <svg viewBox="0 0 20 20" aria-hidden="true">
              <path fill-rule="evenodd" clip-rule="evenodd"
                  d="M10 16C13.3137 16 16 13.3137 16 10C16 6.68629 13.3137 4 10 4C6.68629 4 4 6.68629 4 10C4 13.3137 6.68629 16 10 16ZM10 17.5C14.1421 17.5 17.5 14.1421 17.5 10C17.5 5.85786 14.1421 2.5 10 2.5C5.85786 2.5 2.5 5.85786 2.5 10C2.5 14.1421 5.85786 17.5 10 17.5Z">
              </path>
              <circle cx="10" cy="10" r="4"></circle>
            </svg>
          </button>
        `}
      `}
      <cr-icon-button id="menuButton" iron-icon="cr20:menu"
          title="$i18n{moreActions}" aria-label="$i18n{moreActions}"
          @click="${this.onMenuClick_}">
      </cr-icon-button>
    </div>
  </div>
  ${this.naming_ ? html`
    <div id="namePrompt">
      <label for="draftName">$i18n{nameThisArchive}</label>
      <input id="draftName" type="text" spellcheck="false"
          .value="${this.draftName_}" @input="${this.onDraftInput_}"
          @keydown="${this.onDraftKeydown_}">
      ${this.signInSites_.length ? html`
        <label class="signin-choice">
          <input type="checkbox" .checked="${this.useSignIns_}"
              @change="${this.onUseSignInsChange_}">
          ${this.signInChoiceText_()}
        </label>
      ` : ''}
      <div class="prompt-buttons">
        <cr-button @click="${this.onNamingCancelClick_}">
          $i18n{cancel}
        </cr-button>
        <cr-button class="action-button" @click="${this.onNamingStartClick_}">
          $i18n{startRecording}
        </cr-button>
      </div>
    </div>
  ` : ''}
  ${this.listing_ ? html`
    <div id="listPrompt">
      <label for="listUrls">${this.listPromptText_()}</label>
      <textarea id="listUrls" rows="5" spellcheck="false"
          placeholder="$i18n{listPlaceholder}" .value="${this.listUrls_}"
          @input="${this.onListUrlsInput_}" @keydown="${this.onListKeydown_}">
      </textarea>
      ${!this.isCapturing_() ? html`
        <label for="listName">$i18n{archiveName}</label>
        <input id="listName" type="text" spellcheck="false"
            .value="${this.listName_}" @input="${this.onListNameInput_}"
            @keydown="${this.onListKeydown_}">
        ${this.signInSites_.length ? html`
          <label class="signin-choice">
            <input type="checkbox" .checked="${this.useSignIns_}"
                @change="${this.onUseSignInsChange_}">
            ${this.signInChoiceText_()}
          </label>
        ` : ''}
      ` : ''}
      <div class="prompt-error" ?hidden="${!this.listError_}">
        ${this.listError_}
      </div>
      <div class="prompt-buttons">
        <cr-button @click="${this.onListCancelClick_}">
          $i18n{cancel}
        </cr-button>
        <cr-button class="action-button" @click="${this.onListStartClick_}">
          $i18n{startRecording}
        </cr-button>
      </div>
    </div>
  ` : ''}
  ${this.signingIn_ ? html`
    <div id="signInPrompt">
      <label for="signInSite">$i18n{signInPrompt}</label>
      <input id="signInSite" type="text" spellcheck="false"
          placeholder="nytimes.com" .value="${this.signInSite_}"
          @input="${this.onSignInSiteInput_}"
          @keydown="${this.onSignInKeydown_}">
      <div class="hint">$i18n{signInNote}</div>
      <div class="prompt-error" ?hidden="${!this.signInError_}">
        ${this.signInError_}
      </div>
      <div class="prompt-buttons">
        <cr-button @click="${this.onSignInCancelClick_}">
          $i18n{cancel}
        </cr-button>
        <cr-button class="action-button" @click="${this.onSignInOpenClick_}">
          $i18n{openSite}
        </cr-button>
      </div>
    </div>
  ` : ''}
  ${this.hasCapture_() ? html`
    <input id="name" type="text" spellcheck="false" .value="${this.name_}"
        placeholder="${this.namePlaceholder_()}" aria-label="$i18n{archiveName}"
        title="$i18n{archiveNameTooltip}" @change="${this.onNameChange_}"
        @keydown="${this.onNameKeydown_}">
  ` : ''}
  ${this.directory_ ? html`
    <div id="directory" title="${this.directory_}">
      <bdi>${this.directory_}</bdi>
    </div>
    <div id="totals">${this.totalsText_()}</div>
    <div id="visits" ?hidden="${!this.visitText_()}">${this.visitText_()}</div>
    <div id="signedIn" ?hidden="${!this.showSignedIn_()}">
      $i18n{signedInCapture}
    </div>
  ` : html`
    <div class="hint" ?hidden="${this.naming_}">${this.hintText_()}</div>
  `}
  <cr-action-menu id="menu" role-description="$i18n{moreActions}">
    <button class="dropdown-item" ?hidden="${!this.canRename_()}"
        @click="${this.onRenameClick_}">
      $i18n{renameArchive}
    </button>
    <button class="dropdown-item" ?hidden="${this.isReplaying_()}"
        @click="${this.onListClick_}">
      ${this.listMenuText_()}
    </button>
    <button class="dropdown-item" ?hidden="${this.isReplaying_()}"
        @click="${this.onSignInClick_}">
      $i18n{signInMenu}
    </button>
    <button class="dropdown-item" ?hidden="${!this.signInSites_.length}"
        @click="${this.onClearSignInsClick_}">
      $i18n{clearSignInsMenu}
    </button>
    <button class="dropdown-item" ?disabled="${!this.directory_}"
        @click="${this.onShowFolderClick_}">
      ${this.showFolderText_()}
    </button>
    <button class="dropdown-item" @click="${this.onOpenArchiveClick_}">
      $i18n{openArchive}
    </button>
  </cr-action-menu>
  <div id="views" role="tablist">
    <button class="view" role="tab" id="requestsView"
        aria-selected="${this.view_ === 'requests'}"
        @click="${this.onShowRequestsClick_}">
      $i18n{requestsView}
    </button>
    <button class="view" role="tab" id="assistantView"
        aria-selected="${this.view_ === 'assistant'}"
        @click="${this.onShowAssistantClick_}">
      $i18n{assistantView}
    </button>
  </div>
</div>
${this.view_ === 'requests' ? html`
  <input id="filter" type="search" placeholder="${this.filterPlaceholder_()}"
      .value="${this.filter_}" @input="${this.onFilterInput_}">
  <div id="table">
    <div class="row head">
      <span>$i18n{statusColumn}</span><span>$i18n{typeColumn}</span>
      <span class="size">$i18n{sizeColumn}</span><span>$i18n{urlColumn}</span>
    </div>
    ${this.olderNotShown_() > 0 ? html`
      <div class="hint">
        ${loadTimeData.getStringF(
            'olderNotShown', this.olderNotShown_().toLocaleString())}
      </div>
    ` : ''}
    ${this.groups_().map(group => html`
      ${this.hasPages_() ? html`
        <div
            class="page ${group.archived ? 'archived' : ''} ${
                this.isCurrent_(group) ? 'current' : ''}"
            role="button" tabindex="0" data-key="${group.key}"
            data-url="${group.archived ? group.archived.url : ''}"
            data-document="${group.archived ? group.archived.documentUrl : ''}"
            data-scheme="${group.archived ? group.archived.colorScheme : ''}"
            aria-expanded="${this.isExpanded_(group)}"
            title="${this.pageTooltip_(group)}" @click="${this.onPageClick_}"
            @keydown="${this.onPageKeydown_}">
          <div class="page-line">
            <span class="chevron" data-key="${group.key}"
                @click="${this.onChevronClick_}">
              ${this.chevron_(group)}
            </span>
            <span class="page-name ${group.page?.errorPage ? 'error' : ''}">
              ${this.pageName_(group)}
            </span>
            ${this.arrivalText_(group) ? html`
              <span class="arrival">${this.arrivalText_(group)}</span>
            ` : ''}
          </div>
          <div class="page-line">
            <span class="page-url">${this.pageUrlText_(group)}</span>
            <span class="page-totals ${group.missing ? 'error' : ''}">
              ${this.pageTotals_(group)}
            </span>
          </div>
        </div>
      ` : ''}
      ${this.rowsOf_(group).map(exchange => html`
        <div
            class="row ${this.hasPages_() ? 'in-page' : ''} ${
                this.isPageItself_(group, exchange) ? 'page-itself' : ''}"
            title="${this.rowTitle_(exchange)}">
          <span class="${this.isError_(exchange) ? 'error' : ''}"
              title="${this.statusTitle_(exchange)}">
            ${this.statusText_(exchange)}
          </span>
          <span>${this.typeText_(exchange)}</span>
          <span class="size ${exchange.missing ? 'reason' : ''}"
              title="${this.sizeTitle_(exchange)}">
            ${this.sizeText_(exchange)}
          </span>
          <span>
            ${exchange.capturedUrl ? html`
              <span class="closest" title="${this.answeredByTitle_(exchange)}">
                ≈
              </span>
            ` : ''}${exchange.method !== 'GET' ? html`
              <span class="method">${exchange.method}</span>
            ` : ''}${this.urlText_(exchange)}
          </span>
        </div>
      `)}
    `)}
  </div>
` : html`
  <div id="transcript">
    ${this.transcript_.length === 0 ? html`
      <div class="hint">$i18n{assistantHint}</div>
    ` : ''}
    ${this.transcript_.map(item => html`
      <div class="turn ${item.kind}">${item.text}</div>
    `)}
    ${this.agentBusy_ ? html`
      <div class="turn working">…</div>
    ` : ''}
  </div>
  <div id="ask">
    <textarea id="question" rows="2" placeholder="$i18n{assistantPlaceholder}"
        .value="${this.question_}" @input="${this.onQuestionInput_}"
        @keydown="${this.onQuestionKeydown_}">
    </textarea>
    ${this.agentBusy_ ? html`
      <cr-button @click="${this.onStopAgentClick_}">$i18n{stopAgent}</cr-button>
    ` : html`
      <cr-button class="action-button" ?disabled="${!this.question_.trim()}"
          @click="${this.onAskClick_}">
        $i18n{ask}
      </cr-button>
    `}
  </div>
`}
<!--_html_template_end_-->`;
  // clang-format on
}
